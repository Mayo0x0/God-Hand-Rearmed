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

#include <algorithm>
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
        uint32_t g_lastEndPc = 0, g_lastRa = 0; // where the last callGuest ended, and $ra then (diagnostics)
        uint8_t g_p2Rec[kPadRecSize] = {}; // P2's pad record between frames (host side; swapped into GameWork+0x178)
        uint32_t g_p2 = 0;       // P2's object (guest address), 0 = none
        std::unordered_map<uint32_t, uint32_t> g_target; // enemy -> the Gene it goes for (cleared on each spawn)
        uint32_t g_p2BarOf = 0; // the bar g_p2Bar was copied from (0: copy P1's on next use)
        // Player 1's bar extent this frame / last frame (barLayout, hud_layout units): x0 x1 y0 y1.
        float g_extNow[4] = {1e9f, -1e9f, 1e9f, -1e9f}, g_ext[4] = {0, 0, 0, 0}; // x0 x1 y0 y1
        bool g_extSeen = false;
        uint32_t g_p1 = 0;       // P1 while P2 moves
        bool g_swapped = false;
        uint32_t g_moves = 0;

        uint32_t rd32(uint32_t a) { uint32_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }
        int16_t rd16s(uint32_t a) { int16_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 2); return v; }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 4); }
        float rdf(uint32_t a) { float v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }

        bool isGene(uint32_t obj) { return obj && rd32(obj + kVtablePtr) == kGeneVtable; }

        // A guest function run to its end on a copy of the registers; returns $v0. Unlike buck_breaker's callGuest it
        // keeps dispatching as the EE scheduler does (lookupFunction(pc), call, again): a computed jump the generated
        // code leaves to the dispatcher (a switch's `jr` through a jump table, e.g. 0x2C7364 under
        // cIDBase_transSprite) returns with pc at the target, and one call alone stopped there (player 2's bar drew
        // nothing). $ra is the hook's own pc, so the function's `jr ra` ends the loop.
        uint32_t callGuest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address,
                           std::initializer_list<uint32_t> args)
        {
            if (!runtime->hasFunction(address))
                return 0;
            const R5900Context saved = *ctx;
            const uint32_t back = saved.pc; // the hooked instruction: a valid address the call never runs itself
            int reg = 4;
            for (uint32_t a : args)
            {
                if (reg > 11)
                    break;
                SET_GPR_U32(ctx, reg, a); // a macro: it evaluates the index more than once (no reg++ inside)
                ++reg;
            }
            SET_GPR_U32(ctx, 31, back);
            ctx->pc = address;
            runtime->eeScheduler().beginHostCall();
            for (int step = 0; step < 100000 && ctx->pc != back; ++step)
            {
                if (ctx->pc == 0u || !runtime->hasFunction(ctx->pc))
                {
                    KM_WARN(Game, "coop: host call to 0x" << std::hex << address << " stopped at pc 0x" << ctx->pc);
                    break;
                }
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
            }
            runtime->eeScheduler().endHostCall();
            const uint32_t v0 = GPR_U32(ctx, 2);
            g_lastEndPc = ctx->pc;
            g_lastRa = GPR_U32(ctx, 31);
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

        // `who` beside `anchor`: the anchor's position (getPos, slot 0x68) + 1.5 m on x, through who's setPos (slot
        // 0x70). The vector is built in the guest stack below $sp; callGuest's copy of $sp is lowered past it.
        void placeBeside(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t anchor, uint32_t who)
        {
            const uint32_t pos = callVirtual(rdram, ctx, runtime, anchor, 0x68u, {});
            if (!pos)
                return;
            const uint32_t sp = GPR_U32(ctx, 29);
            const uint32_t vec = (sp - 0x100u) & ~0xFu;
            std::memcpy(g_ram + (vec & PS2_RAM_MASK), g_ram + (pos & PS2_RAM_MASK), 16);
            const float x = rdf(vec) + 1.5f;
            std::memcpy(g_ram + (vec & PS2_RAM_MASK), &x, 4);
            SET_GPR_U32(ctx, 29, vec - 0x40u);
            callVirtual(rdram, ctx, runtime, who, 0x70u, {vec});
            SET_GPR_U32(ctx, 29, sp);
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
            placeBeside(rdram, ctx, runtime, p1, p2);
            std::memcpy(g_p2Rec, g_ram + ((work::kAddress + kPadRec) & PS2_RAM_MASK), kPadRecSize);
            g_p2 = p2;
            g_moves = 0;
            g_target.clear();
            g_p2BarOf = 0;
            KM_INFO(Game, "coop: player 2 spawned at 0x" << std::hex << p2 << " (player 1 0x" << p1 << ")");
        }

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

        // Shared camera. cPlCamera follows one object (pose.obj +0x3F0 / target +0x470: P1) from behind, in its frame.
        // For the camera's update (cCamManager_update 0x138FC8, hooks at its entry and at 0x139004 where both exits
        // meet) P1's position (+0xF0 -> the translation of his world matrix) is the midpoint of both Genes, put back
        // right after: the camera looks between them, nothing else sees the move. The eye's distance (Rearmed's orbit
        // hook, camera.cpp) is scaled by cameraZoom(): out with the players' separation, eased.
        constexpr float kLeash = 12.0f;     // metres apart: P2 is brought back beside P1
        constexpr float kZoomFrom = 2.0f;   // metres apart before the camera starts to pull back
        constexpr float kZoomPerM = 0.12f;  // extra distance factor per metre beyond that
        constexpr float kZoomMax = 2.2f;
        uint8_t g_camSaved[16] = {};
        uint32_t g_camPos = 0;              // P1's position vector while it holds the midpoint
        float g_zoom = 1.0f;
        std::atomic<float> g_zoomOut{1.0f}; // read by camera.cpp's orbit hook (game thread)

        void cameraBegin(uint8_t *, R5900Context *, PS2Runtime *)
        {
            g_camPos = 0;
            const uint32_t p1 = rd32(kPlayerObj);
            if (!g_p2 || !isGene(g_p2) || !isGene(p1) || g_swapped || g_retargeted)
            {
                g_zoomOut.store(1.0f, std::memory_order_relaxed);
                return;
            }
            const uint32_t a = rd32(p1 + 0xF0u), b = rd32(g_p2 + 0xF0u);
            const float sep = std::sqrt(dist2(p1, g_p2));
            const float want = std::min(kZoomMax, 1.0f + std::max(0.0f, sep - kZoomFrom) * kZoomPerM);
            g_zoom += (want - g_zoom) * 0.1f; // the camera's own easing rate (its fov eases by 0.1 a frame)
            g_zoomOut.store(g_zoom, std::memory_order_relaxed);
            std::memcpy(g_camSaved, g_ram + (a & PS2_RAM_MASK), 16);
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const float m = (rdf(a + 4u * i) + rdf(b + 4u * i)) * 0.5f;
                std::memcpy(g_ram + ((a + 4u * i) & PS2_RAM_MASK), &m, 4);
            }
            g_camPos = a;
        }

        void cameraEnd(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (!g_camPos)
                return;
            std::memcpy(g_ram + (g_camPos & PS2_RAM_MASK), g_camSaved, 16);
            g_camPos = 0;
        }

        // Gene's move writes his hp into the save data every frame (func_00108AB0 0x10988C: cCoreSave_setVital, data +0x84;
        // max +0x80), which the HUD and the continue screen read. Around P2's move it is put back, so it stays P1's.
        constexpr uint32_t kCoreSave = 0x569B70u; // D_00569B70: cCoreSave, +0 -> the save data
        uint32_t g_vitalSaved[2] = {};
        uint32_t coreData() { return rd32(kCoreSave); }

        // Player 2's bar: the game's own cCockPlBar, run a second time right after P1's is drawn (hook at 0x143468, s4 =
        // the bar): its move (func_00142060: eases the shown hp, sets the gauge entries) and its trans (func_001430E8:
        // draws), both on P2's own copy of the bar's state (bar +0x80..+0x27F: the fields move keeps at +0x90..+0x270 and
        // its three layouts at +0xE0 / +0x190 / +0x210; the next widget starts at +0x280) and with P2's hp and max in the
        // save data for the calls. P1's state is swapped back after; his own move runs again first thing next frame.
        // hud_layout scales both bars and puts P2's to the right of P1's (barLayout below).
        bool g_barPass2 = false;
        uint32_t g_bars = 0;                   // second-bar passes, for the log
        uint32_t g_p1Shown = 0, g_p2Shown = 0; // the hp each bar read (+0x94) after its pass, for the log
        constexpr uint32_t kPlBarMove = 0x142060u;
        constexpr uint32_t kPlBarTrans = 0x1430E8u;
        constexpr uint32_t kBarStateFrom = 0x80u, kBarStateSize = 0x200u;
        uint8_t g_p2Bar[kBarStateSize] = {};

        void swapBarState(uint32_t bar)
        {
            uint8_t tmp[kBarStateSize];
            uint8_t *live = g_ram + ((bar + kBarStateFrom) & PS2_RAM_MASK);
            std::memcpy(tmp, live, kBarStateSize);
            std::memcpy(live, g_p2Bar, kBarStateSize);
            std::memcpy(g_p2Bar, tmp, kBarStateSize);
        }

        void secondBar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_barPass2 || !g_p2 || !isGene(g_p2))
                return;
            const uint32_t data = coreData();
            const uint32_t bar = GPR_U32(ctx, 20);
            if (!data || !bar)
                return;
            if (g_p2BarOf != bar) // first frame (or a new cockpit): P2's bar starts as P1's
            {
                std::memcpy(g_p2Bar, g_ram + ((bar + kBarStateFrom) & PS2_RAM_MASK), kBarStateSize);
                g_p2BarOf = bar;
            }
            const uint32_t saved[2] = {rd32(data + 0x80u), rd32(data + 0x84u)};
            wr32(data + 0x80u, static_cast<uint32_t>(static_cast<int32_t>(rd16s(g_p2 + 0x548u))));
            wr32(data + 0x84u, static_cast<uint32_t>(static_cast<int32_t>(std::max<int16_t>(0, hp(g_p2)))));
            if (g_extNow[0] < g_extNow[1])
            {
                std::memcpy(g_ext, g_extNow, sizeof(g_ext));
                g_extSeen = true;
            }
            g_extNow[0] = g_extNow[2] = 1e9f;
            g_extNow[1] = g_extNow[3] = -1e9f;
            swapBarState(bar);
            g_barPass2 = true;
            ++g_bars;
            // As the cockpit calls them: move from its widget loop (0x140F10, a2 0xCC there), trans from 0x141588
            // (a2 5); a0 = a1 = the bar in both.
            callGuest(rdram, ctx, runtime, kPlBarMove, {bar, bar, 0xCCu});
            callGuest(rdram, ctx, runtime, kPlBarTrans, {bar, bar, 5u});
            g_barPass2 = false;
            g_p2Shown = rd32(bar + 0x94u); // the hp P2's bar read (move: sw v0,0x94 after getVital)
            swapBarState(bar);
            g_p1Shown = rd32(bar + 0x94u);
            wr32(data + 0x80u, saved[0]);
            wr32(data + 0x84u, saved[1]);
        }

        // Both bars side by side: hud_layout reports each frame's extent of P1's bar (as drawn by the game, before this
        // change) and scales every player-bar vertex about its bottom-left corner; P2's pass is moved right by one
        // scaled bar width and a gap. Last frame's extent is used, so nothing moves before one has been seen.
        constexpr float kBarScale = 0.62f, kBarGap = 6.0f;

        // MoveObj 0x30F15C: $a1 = the object about to move.
        void beforeMove(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = GPR_U32(ctx, 5);
            if (!g_p2 || !isGene(g_p2))
                return;
            const uint32_t p1 = rd32(kPlayerObj);
            if (obj == g_p2)
            {
                // Leash: further apart than the shared camera can show, P2 comes back beside P1 (P1 leads: doors,
                // events and the camera's frame are his).
                if (isGene(p1) && hp(p1) > 0 && hp(g_p2) > 0 && dist2(p1, g_p2) > kLeash * kLeash)
                {
                    placeBeside(rdram, ctx, runtime, p1, g_p2);
                    KM_INFO(Game, "coop: leash, player 2 brought back beside player 1");
                }
                g_p1 = p1;
                if (const uint32_t data = coreData())
                {
                    g_vitalSaved[0] = rd32(data + 0x80u);
                    g_vitalSaved[1] = rd32(data + 0x84u);
                }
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
            if (const uint32_t data = coreData())
            {
                wr32(data + 0x80u, g_vitalSaved[0]);
                wr32(data + 0x84u, g_vitalSaved[1]);
            }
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
                                            << " | enemies " << g_enemies << " on p2 " << g_onP2 << " | zoom " << g_zoom << " | save hp " << (coreData() ? int(rd32(coreData() + 0x84u)) : -1)
                                            << " p2 bars " << g_bars << " shown p1 " << g_p1Shown << " p2 " << g_p2Shown
                                            << " bar ext " << g_ext[0] << ".." << g_ext[1] << " x " << g_ext[2] << ".." << g_ext[3]);
            }
            g_enemies = g_onP2 = 0; // P2 moves once a frame: the counts are per frame
        }
    }

    float cameraZoom() { return g_zoomOut.load(std::memory_order_relaxed); }
    bool hudP2Pass() { return g_barPass2; }
    bool barLayout(bool p2, float &ax, float &ay, float &scale, float &dx)
    {
        if (!g_extSeen || !g_p2 || !isGene(g_p2))
            return false;
        ax = g_ext[0];
        ay = g_ext[3];
        scale = kBarScale;
        dx = p2 ? (g_ext[1] - g_ext[0]) * kBarScale + kBarGap : 0.0f;
        return true;
    }

    void noteBarExtent(float x0, float x1, float y0, float y1)
    {
        g_extNow[0] = std::min(g_extNow[0], x0);
        g_extNow[1] = std::max(g_extNow[1], x1);
        g_extNow[2] = std::min(g_extNow[2], y0);
        g_extNow[3] = std::max(g_extNow[3], y1);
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
        ps2xRegisterHostHook("km_coop_camera_begin", &cameraBegin);
        ps2xRegisterHostHook("km_coop_camera_end", &cameraEnd);
        ps2xRegisterHostHook("km_coop_plbar", &secondBar);
        const char *v = std::getenv("KAMITE_COOP");
        const bool on = g_ram && v && *v && *v != '0';
        ps2xSetPatchFlag("coop", on);
        if (on)
            KM_INFO(Game, "coop: on (player 2 = controller 2)");
    }
}
