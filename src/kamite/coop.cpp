// Local co-op prototype (KAMITE_COOP=1, patch flag "coop"): a second Gene driven by controller 2.
//
// Retail facts this rests on (boot ELF addresses; god-hand-decomp names):
// - func_0031A808 already polls pad port 2 into its raw buffer +0x480, but decodes it into the second pad block
//   (GameWork+0x7C) with source 0 = neutral. kamite.toml's conditional patches make that source 2 (port 2).
// - func_0031C4E0 makes Gene: CreateObj(0x100, 0xFFFF), then vt->initial, which sets GameWork.playerObj = this.
//   Our hook at its end (0x31C580, the player branch only) makes a second one the same way and puts playerObj back.
// - MoveObj (0x30F090) calls every object's vt->move. Around P2's move (hooks 0x30F15C / 0x30F170) the pad blocks
//   GameWork+0x00 and +0x7C are swapped and playerObj points at P2, so the unchanged game code runs P2 as "the player"
//   with pad 2. Enemies still target P1 (playerObj outside P2's move).
#include "kamite/coop.h"

#include "kamite/game_layout.h"
#include "kamite/log.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sstream>
#include <unordered_map>

namespace kamite::coop
{
    namespace
    {
        namespace work = game::GameWork;

        constexpr uint32_t kCreateObj = 0x30FA98u;
        constexpr uint32_t kHasRoom = 0x30FB70u;      // func_0030FB70: both object lists have room for this kind
        constexpr uint32_t kGeneKind = 0x100u;
        constexpr uint32_t kGeneVtable = 0x41D220u; // set at +0x214 by Gene's constructor (0x107EC8)
        constexpr uint32_t kVtablePtr = 0x214u;
        constexpr uint32_t kPadBlock = 0x7Cu;       // one decoded pad block (func_0031B560)
        constexpr uint32_t kPlayerObj = work::kAddress + work::kPlayerObj;
        constexpr uint32_t kPlayerFlags = 0x747A34u;  // GameWork+0x594; bit 0x10000 = GAMEWORK_PLAYER_READY (decomp)
        constexpr uint32_t kPlayerReady = 0x10000u;

        // The pad record (decomp PadRec.h, 0x88 bytes) PadRec_update builds from the block each frame: mapped buttons,
        // stick direction bits, stickX / stickY. Gene steers by it. Retail builds it for pad 1 only, at GameWork+0x178.
        constexpr uint32_t kPadRecUpdate = 0x31AFE0u; // PadRec_update(pad work, out rec, in block)
        constexpr uint32_t kPadRec = 0x178u;
        constexpr uint32_t kPadRecSize = 0x88u;

        uint8_t *g_ram = nullptr;
        uint8_t g_p2Rec[kPadRecSize] = {}; // P2's pad record between frames (host side; swapped into GameWork+0x178)
        uint32_t g_p2 = 0;       // P2's object (guest address), 0 = none
        std::unordered_map<uint32_t, uint32_t> g_target; // enemy -> the Gene it goes for (cleared on each spawn)
        uint32_t g_p1 = 0;       // P1 while P2 moves
        bool g_swapped = false;
        uint32_t g_moves = 0;

        uint32_t rd32(uint32_t a) { uint32_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }
        int16_t rd16s(uint32_t a) { int16_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 2); return v; }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 4); }
        float rdf(uint32_t a) { float v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }

        bool isGene(uint32_t obj) { return obj && rd32(obj + kVtablePtr) == kGeneVtable; }

        // A guest function run to its end on a copy of the registers (as buck_breaker's callGuest); returns $v0.
        uint32_t callGuest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address,
                           std::initializer_list<uint32_t> args)
        {
            if (!runtime->hasFunction(address))
                return 0;
            PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(address);
            if (!fn)
                return 0;
            const R5900Context saved = *ctx;
            int reg = 4;
            for (uint32_t a : args)
            {
                if (reg > 11)
                    break;
                SET_GPR_U32(ctx, reg, a); // a macro: it evaluates the index more than once (no reg++ inside)
                ++reg;
            }
            ctx->pc = address;
            runtime->eeScheduler().beginHostCall();
            fn(rdram, ctx, runtime);
            runtime->eeScheduler().endHostCall();
            const uint32_t v0 = GPR_U32(ctx, 2);
            *ctx = saved;
            return v0;
        }

        // A virtual call through the game's table (entry: delta short at `slot`, function at `slot` + 4).
        uint32_t callVirtual(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t obj, uint32_t slot,
                             std::initializer_list<uint32_t> rest)
        {
            const uint32_t vt = rd32(obj + kVtablePtr);
            const uint32_t self = obj + static_cast<uint32_t>(static_cast<int32_t>(rd16s(vt + slot)));
            const uint32_t fn = rd32(vt + slot + 4u);
            uint32_t args[8] = {self};
            size_t n = 1;
            for (uint32_t a : rest)
                args[n++] = a;
            switch (n)
            {
            case 1: return callGuest(rdram, ctx, runtime, fn, {args[0]});
            case 2: return callGuest(rdram, ctx, runtime, fn, {args[0], args[1]});
            default: return callGuest(rdram, ctx, runtime, fn, {args[0], args[1], args[2]});
            }
        }

        void swapRec()
        {
            uint8_t tmp[kPadRecSize];
            uint8_t *rec = g_ram + ((work::kAddress + kPadRec) & PS2_RAM_MASK);
            std::memcpy(tmp, rec, kPadRecSize);
            std::memcpy(rec, g_p2Rec, kPadRecSize);
            std::memcpy(g_p2Rec, tmp, kPadRecSize);
        }

        // P2's whole input in the places P1's is read from: the decoded block (GameWork+0x00 <-> +0x7C) and the pad
        // record (GameWork+0x178 <-> g_p2Rec). Called twice: in, then out.
        void swapPads()
        {
            uint8_t tmp[kPadBlock];
            uint8_t *a = g_ram + (work::kAddress & PS2_RAM_MASK);
            std::memcpy(tmp, a, kPadBlock);
            std::memmove(a, a + kPadBlock, kPadBlock);
            std::memcpy(a + kPadBlock, tmp, kPadBlock);
            swapRec();
        }

        // 0x31AF28: func_0031A808's epilogue, after both pads are decoded ($s1 = the pad work). Builds P2's pad record
        // from the pad-2 block the way retail builds P1's (PadRec_update at 0x31ABB8), in GameWork+0x178 so that
        // anything the update keeps relative to the record stays in place, then puts P1's back.
        void padRecP2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!g_p2)
                return;
            swapRec();
            callGuest(rdram, ctx, runtime, kPadRecUpdate,
                      {GPR_U32(ctx, 17), work::kAddress + kPadRec, work::kAddress + kPadBlock});
            swapRec();
        }

        // 0x31C5A0: func_0031C4E0's epilogue, after P1 is made and placed (func_0031C5C0). Both branches end here
        // (the recompiler hooks plain instructions only); the boot / title room (no player) makes a stand-in instead.
        void spawnP2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t p1 = rd32(kPlayerObj);
            g_p2 = 0;
            if (static_cast<uint16_t>(rd32(work::kAddress + work::kRoom)) == work::kTitleRoom || !isGene(p1))
                return;
            // Gene's allocator (AllocAndInitSystem_312F00) refuses while GAMEWORK_PLAYER_READY is set: one player.
            const uint32_t flags = rd32(kPlayerFlags);
            wr32(kPlayerFlags, flags & ~kPlayerReady);
            const uint32_t p2 = callGuest(rdram, ctx, runtime, kCreateObj, {kGeneKind, 0xFFFFu});
            wr32(kPlayerFlags, flags);
            if (!p2)
            {
                const uint32_t room = callGuest(rdram, ctx, runtime, kHasRoom, {kGeneKind, 0xFFFFu});
                KM_WARN(Game, "coop: CreateObj(0x100) for player 2 failed; flags 0x" << std::hex << flags
                                  << ", object lists have room: " << room);
                return;
            }
            const uint32_t ok = callVirtual(rdram, ctx, runtime, p2, 0x40u, {}); // vt->initial
            wr32(kPlayerObj, p1);                                                    // initial made P2 "the player"
            if (!ok || !isGene(p2))
            {
                KM_WARN(Game, "coop: player 2 initial failed (ok=" << ok << ")");
                return;
            }
            // P2 beside P1: P1's position (getPos, slot 0x68) + 1.5 m on x, through P2's setPos (slot 0x70). The
            // vector is built in the guest stack below $sp; callGuest's copy of $sp is lowered past it.
            const uint32_t pos = callVirtual(rdram, ctx, runtime, p1, 0x68u, {});
            if (pos)
            {
                const uint32_t sp = GPR_U32(ctx, 29);
                const uint32_t vec = (sp - 0x100u) & ~0xFu;
                std::memcpy(g_ram + (vec & PS2_RAM_MASK), g_ram + (pos & PS2_RAM_MASK), 16);
                const float x = rdf(vec) + 1.5f;
                std::memcpy(g_ram + (vec & PS2_RAM_MASK), &x, 4);
                SET_GPR_U32(ctx, 29, vec - 0x40u);
                callVirtual(rdram, ctx, runtime, p2, 0x70u, {vec});
                SET_GPR_U32(ctx, 29, sp);
            }
            std::memcpy(g_p2Rec, g_ram + ((work::kAddress + kPadRec) & PS2_RAM_MASK), kPadRecSize);
            g_p2 = p2;
            g_moves = 0;
            g_target.clear();
            KM_INFO(Game, "coop: player 2 spawned at 0x" << std::hex << p2 << " (player 1 0x" << p1 << ")");
        }

        // MoveObj 0x30F15C: $a1 = the object about to move.
        // Enemies (actor ids 0x200..0x2FF, cObj.actorId +0x2FE) read "the player" (playerObj, Getplayer) during their own
        // move: distances, angles, attacks. Around each enemy's move playerObj is its target: the nearer living Gene,
        // switched only when the other one is kSwitchMargin closer (no flip-flopping between equally near players).
        constexpr float kSwitchMargin = 2.0f;
        bool g_retargeted = false;
        uint32_t g_onP2 = 0, g_enemies = 0; // this frame's count, for the log

        bool isEnemy(uint32_t obj)
        {
            uint16_t id;
            std::memcpy(&id, g_ram + ((obj + 0x2FEu) & PS2_RAM_MASK), 2);
            return id >= 0x200u && id < 0x300u;
        }
        int16_t hp(uint32_t gene) { return rd16s(gene + 0x54Au); } // cGameObj.hp
        float dist2(uint32_t a, uint32_t b)
        {
            const uint32_t pa = rd32(a + 0xF0u), pb = rd32(b + 0xF0u); // cModel.pos
            const float dx = rdf(pa) - rdf(pb), dz = rdf(pa + 8u) - rdf(pb + 8u);
            return dx * dx + dz * dz;
        }
        uint32_t chooseTarget(uint32_t enemy, uint32_t p1)
        {
            const bool p1Up = hp(p1) > 0, p2Up = hp(g_p2) > 0;
            if (!p2Up)
                return p1;
            if (!p1Up)
                return g_p2;
            const float d1 = dist2(enemy, p1), d2 = dist2(enemy, g_p2);
            auto it = g_target.find(enemy);
            uint32_t target = it == g_target.end() ? (d2 < d1 ? g_p2 : p1) : it->second;
            const float mine = target == g_p2 ? d2 : d1, other = target == g_p2 ? d1 : d2;
            if (std::sqrt(other) + kSwitchMargin < std::sqrt(mine))
                target = target == g_p2 ? p1 : g_p2;
            g_target[enemy] = target;
            return target;
        }

        // MoveObj 0x30F15C: $a1 = the object about to move.
        void beforeMove(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t obj = GPR_U32(ctx, 5);
            if (!g_p2 || !isGene(g_p2))
                return;
            const uint32_t p1 = rd32(kPlayerObj);
            if (obj == g_p2)
            {
                g_p1 = p1;
                swapPads();
                wr32(kPlayerObj, g_p2);
                g_swapped = true;
                return;
            }
            if (!isGene(p1) || !isEnemy(obj))
                return;
            ++g_enemies;
            if (chooseTarget(obj, p1) != g_p2)
                return;
            ++g_onP2;
            g_p1 = p1;
            wr32(kPlayerObj, g_p2);
            g_retargeted = true;
        }

        // MoveObj 0x30F170: $a0 = the object that just moved.
        void afterMove(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (g_retargeted)
            {
                wr32(kPlayerObj, g_p1);
                g_retargeted = false;
                return;
            }
            if (!g_swapped)
                return;
            swapPads();
            wr32(kPlayerObj, g_p1);
            g_swapped = false;
            if ((++g_moves % 75u) == 1u) // every 2.5 s at 30 FPS: evidence for the headless test
            {
                const auto pos = [](uint32_t obj) {
                    const uint32_t v = rd32(obj + 0xF0u); // cModel.pos -> the world position
                    std::ostringstream s;
                    s.setf(std::ios::fixed);
                    s.precision(2);
                    s << "(" << rdf(v) << ", " << rdf(v + 4u) << ", " << rdf(v + 8u) << ")";
                    return s.str();
                };
                KM_INFO(Game, "coop: move " << g_moves << " p1 " << pos(g_p1) << " mode " << int(g_ram[(g_p1 & PS2_RAM_MASK) + 0x2F4])
                                            << " | p2 " << pos(g_p2) << " mode " << int(g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F4])
                                            << " pad2 held 0x" << std::hex << rd32(work::kAddress + kPadBlock)
                                            << std::dec << " | hp p1 " << hp(g_p1) << "/" << rd16s(g_p1 + 0x548u)
                                            << " p2 " << hp(g_p2) << "/" << rd16s(g_p2 + 0x548u)
                                            << " | enemies " << g_enemies << " on p2 " << g_onP2);
            }
            g_enemies = g_onP2 = 0; // P2 moves once a frame: the counts are per frame
        }
    }

    void testPad2(ps2x::iop::PadInputState &state)
    {
        static const bool on = [] { const char *v = std::getenv("KAMITE_COOP_TEST_P2"); return v && *v && *v != '0'; }();
        if (!on)
            return;
        static std::atomic<uint32_t> polls{0};
        const uint32_t t = polls.fetch_add(1u) % 120u; // one poll a vblank: a 2 s loop
        state = {};
        state.connected = true;
        if (t < 60u)
            state.leftY = 0x00u; // left stick up: walk forward (tank controls)
        if (t >= 60u && t < 64u)
        {
            state.buttons = 0x8000u; // Square (active high; the DS2 wire is ~buttons)
            state.pressure[static_cast<size_t>(ps2x::iop::PadPressure::Square)] = 0xFFu;
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_ram = runtime.memory().getRDRAM();
        ps2xRegisterHostHook("km_coop_spawn", &spawnP2);
        ps2xRegisterHostHook("km_coop_before_move", &beforeMove);
        ps2xRegisterHostHook("km_coop_after_move", &afterMove);
        ps2xRegisterHostHook("km_coop_pad_rec", &padRecP2);
        const char *v = std::getenv("KAMITE_COOP");
        const bool on = g_ram && v && *v && *v != '0';
        ps2xSetPatchFlag("coop", on);
        if (on)
            KM_INFO(Game, "coop: on (player 2 = controller 2)");
    }
}
