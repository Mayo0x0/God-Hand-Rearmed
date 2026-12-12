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
#include "kamite/netplay.h"
#include "runtime/ps2_save_state.h"
#include "ps2_host_input.h"

#include "kamite/debug_tools.h"
#include "kamite/paths.h"

#include "kamite/game_layout.h"
#include "kamite/log.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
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
        bool g_on = false; // KAMITE_COOP
        bool g_wantP2 = true; // L3+R3 on controller 2 toggles player 2 (toggleP2)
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
        // Player 2 leads: while his Gene is in the roulette and the move it starts, he is "the player" (playerObj) for
        // the whole frame - the wheel, the action button that carries out the pick, the cast and its camera all follow
        // it - and P1 is the player only for his own move. The pick starts its move in a phase of its own (0x23, 0x1D...,
        // cases coop44/45); leading ends when P2's Gene leaves that phase (or after 30 s, or when he is down).
        bool g_leads = false;
        uint32_t g_leadP1 = 0, g_leadMoves = 0;
        uint8_t g_leadPhase = 0; // the phase the pick started (0: still in the wheel)
        uint32_t g_moves = 0;

        uint32_t rd32(uint32_t a) { uint32_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }
        int16_t rd16s(uint32_t a) { int16_t v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 2); return v; }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 4); }
        float rdf(uint32_t a) { float v; std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4); return v; }

        bool isGene(uint32_t obj) { return obj && rd32(obj + kVtablePtr) == kGeneVtable; }

        // Defined with player 2's data and menus further down.
        void menuFrame();
        void initP2Data();
        int setLive(int who);
        bool screenOpen();
        void fullVitalIfDead();
        uint32_t player1();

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
            menuFrame();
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
            if (!g_wantP2) // sent away with L3+R3 on controller 2: stays away until called back
                return;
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
            initP2Data();
            fullVitalIfDead();
            const int was = setLive(2); // his initial reads hp and max from the record
            const uint32_t ok = callVirtual(rdram, ctx, runtime, p2, 0x40u, {}); // vt->initial
            setLive(was);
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
        bool isProp(uint32_t obj)
        {
            uint16_t id;
            std::memcpy(&id, g_ram + ((obj + 0x2FEu) & PS2_RAM_MASK), 2);
            return id >= 0x300u && id < 0x400u && rd32(obj + 0xF0u) != 0u;
        }
        bool g_propSwapped = false;
        int g_propLive = 1;
        int16_t hp(uint32_t gene) { return rd16s(gene + 0x54Au); } // cGameObj.hp
        float dist2(uint32_t a, uint32_t b)
        {
            const uint32_t pa = rd32(a + 0xF0u), pb = rd32(b + 0xF0u); // cModel.pos
            const float dx = rdf(pa) - rdf(pb), dz = rdf(pa + 8u) - rdf(pb + 8u);
            return dx * dx + dz * dz;
        }
        bool g_testOnP2 = false; // testEnemiesOnP2
        uint32_t chooseTarget(uint32_t enemy, uint32_t p1)
        {
            const bool p1Up = hp(p1) > 0, p2Up = hp(g_p2) > 0;
            if (!p2Up)
                return p1;
            if (!p1Up || g_testOnP2)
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


        // Camera modes, cycled by Select on controller 2 in play (menuFrame): 0 centre (the midpoint, zoom with the
        // players' separation), 1 overview (further out and higher), 2 side view (looking across the line between the
        // players, fighting-game style; eased, keeps the side nearer the current view).
        constexpr int kCamModes = 3;
        constexpr const char *kCamModeNames[kCamModes] = {"centre", "overview", "side view"};
        constexpr float kOverviewZoom = 1.6f, kOverviewPitch = 0.35f; // extra distance factor; extra pitch (radians, ~20 deg)
        int g_camMode = 0;
        float g_lineX = 0.0f, g_lineZ = 0.0f; // P1 -> P2 on the floor, before the camera's midpoint trick
        float g_sideYaw = 0.0f;               // the side view's eased camera yaw (Gene's convention)
        bool g_sideInit = false;
        constexpr uint32_t kPlCamera = 0x463050u; // D_00463050: the cPlCamera (look +0x200, eye +0x210)
        uint8_t g_eyeSaved[16] = {};              // the game's eye while the side view's turned one is in place
        bool g_eyeTurned = false;
        float g_pitchOut = 0.0f;              // extra pitch for camera.cpp (eased)

        float wrapPi(float a)
        {
            while (a > 3.14159265f)
                a -= 6.28318531f;
            while (a < -3.14159265f)
                a += 6.28318531f;
            return a;
        }

        bool g_viewPass = false;   // drawBegin is running the camera's update for this machine's view
        uint32_t g_camManager = 0; // cCamManager_update's $a0

        void cameraBegin(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            if (g_viewPass)
                return;
            g_camManager = GPR_U32(ctx, 4);
            g_camPos = 0;
            const uint32_t p1 = rd32(kPlayerObj);
            // Online the game's camera is P1's, as in single player, on both machines (drawBegin: each machine's view).
            if (!g_p2 || !isGene(g_p2) || !isGene(p1) || g_swapped || g_retargeted || g_leads || netplay::localPlayer())
            {
                g_zoomOut.store(1.0f, std::memory_order_relaxed);
                g_pitchOut = 0.0f;
                g_sideInit = false;
                return;
            }
            const uint32_t a = rd32(p1 + 0xF0u), b = rd32(g_p2 + 0xF0u);
            g_lineX = rdf(b) - rdf(a);
            g_lineZ = rdf(b + 8u) - rdf(a + 8u);
            const float sep = std::sqrt(dist2(p1, g_p2));
            float want = std::min(kZoomMax, 1.0f + std::max(0.0f, sep - kZoomFrom) * kZoomPerM);
            if (g_camMode == 1)
                want *= kOverviewZoom;
            g_pitchOut += ((g_camMode == 1 ? kOverviewPitch : 0.0f) - g_pitchOut) * 0.1f;
            g_zoom += (want - g_zoom) * 0.1f; // the camera's own easing rate (its fov eases by 0.1 a frame)
            g_zoomOut.store(g_zoom, std::memory_order_relaxed);
            std::memcpy(g_camSaved, g_ram + (a & PS2_RAM_MASK), 16);
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const float m = (rdf(a + 4u * i) + rdf(b + 4u * i)) * 0.5f;
                std::memcpy(g_ram + ((a + 4u * i) & PS2_RAM_MASK), &m, 4);
            }
            // Side view, after the camera's update (cameraEnd): its eye turned about its look point so that it looks
            // across the line between the players. The game's own eye is put back here first, so the camera's own
            // easing never sees the turn. (Turning P1's facing or matrix for the update did not move the camera: it keeps
            // its own heading.)
            if (g_eyeTurned)
            {
                std::memcpy(g_ram + ((kPlCamera + 0x210u) & PS2_RAM_MASK), g_eyeSaved, 16);
                g_eyeTurned = false;
            }
            g_camPos = a;
        }

        void cameraEnd(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (g_viewPass)
                return;
            if (!g_camPos)
                return;
            std::memcpy(g_ram + (g_camPos & PS2_RAM_MASK), g_camSaved, 16);
            if (g_camMode != 2)
                return;
            const uint32_t look = kPlCamera + 0x200u, eye = kPlCamera + 0x210u;
            const float vx = rdf(look) - rdf(eye), vz = rdf(look + 8u) - rdf(eye + 8u);
            if (vx * vx + vz * vz < 0.01f)
                return;
            const float viewYaw = std::atan2(vx, vz); // yaw = atan2(x, z), as Gene's
            if (!g_sideInit)
            {
                g_sideYaw = viewYaw;
                g_sideInit = true;
            }
            if (g_lineX * g_lineX + g_lineZ * g_lineZ > 1.0f) // closer than 1 m the line's direction is noise
            {
                const float lineYaw = std::atan2(g_lineX, g_lineZ);
                const float s1 = wrapPi(lineYaw + 1.5707963f), s2 = wrapPi(lineYaw - 1.5707963f);
                const float target = std::fabs(wrapPi(s1 - g_sideYaw)) <= std::fabs(wrapPi(s2 - g_sideYaw)) ? s1 : s2;
                g_sideYaw = wrapPi(g_sideYaw + wrapPi(target - g_sideYaw) * 0.08f);
            }
            const float d = wrapPi(g_sideYaw - viewYaw), c = std::cos(d), s = std::sin(d);
            const float nx = vx * c + vz * s, nz = vz * c - vx * s; // the view turned by d
            std::memcpy(g_eyeSaved, g_ram + (eye & PS2_RAM_MASK), 16);
            const float ex = rdf(look) - nx, ez = rdf(look + 8u) - nz;
            std::memcpy(g_ram + (eye & PS2_RAM_MASK), &ex, 4);
            std::memcpy(g_ram + ((eye + 8u) & PS2_RAM_MASK), &ez, 4);
            g_eyeTurned = true;
            g_camPos = 0;
        }

        // ---- Online: each machine's own view ---------------------------------------------------------------------------
        // The camera's update also picks the area camera (cAreaCamManager_selectArea) and the game reads its state (a door
        // scene ran on one machine only while each machine's camera followed its own player). So the game's camera is the
        // same on both machines: P1's, updated in Move as in single player. Only for the frame's drawing (Trans) player 2's
        // machine puts in a camera of its own, updated from its last frame's with P2 as the player, and after the drawing
        // the game's camera is back. Both machines put the game's camera back after Trans, so what Trans writes into it
        // is lost on both alike. KAMITE_COOP_TEST_VIEW=p2: the view without netplay (test).
        // Written by cCamManager_update (a RAM diff around it, 3000 frames): the manager 0x463050..0x463BF0 (its flags
        // +0x1028 read with it) and the camera 0x5CAEB0..0x5CAFE0; the rest were the stack and a few words other threads
        // write.
        constexpr uint32_t kCamUpdate = 0x138FC8u;
        constexpr uint32_t kCamRanges[][2] = {{0x463050u, 0x464080u}, {0x5CAEB0u, 0x5CAFE0u}};
        constexpr uint32_t kCamBytes = (0x464080u - 0x463050u) + (0x5CAFE0u - 0x5CAEB0u);
        constexpr uint32_t kCamFlags = 0x463050u + 0x1028u; // cCamManager +0x1028 (isCk_CamClass)
        constexpr uint32_t kCamLook = kPlCamera + 0x200u;
        uint8_t g_gameCam[kCamBytes], g_viewCam[kCamBytes];
        bool g_drawSwap = false, g_viewValid = false;

        void camSave(uint8_t *to)
        {
            for (const auto &r : kCamRanges)
            {
                std::memcpy(to, g_ram + r[0], r[1] - r[0]);
                to += r[1] - r[0];
            }
        }
        void camLoad(const uint8_t *from)
        {
            for (const auto &r : kCamRanges)
            {
                std::memcpy(g_ram + r[0], from, r[1] - r[0]);
                from += r[1] - r[0];
            }
        }
        bool ownView()
        {
            // KAMITE_COOP_TEST_VIEW=p2: the view without netplay; =shared: none online either (the join draws P1's view).
            static const std::string test = [] { const char *v = std::getenv("KAMITE_COOP_TEST_VIEW"); return std::string(v ? v : ""); }();
            return (netplay::localPlayer() == 2 && test != "shared") || test == "p2";
        }

        // Online the roulette wheel (a cockpit widget, one for both) shows only on the machine of the player who opened
        // it: on the other its trans is the empty cCockGetPoint_setData (0x13E2F8) for the drawing, put back after.
        // The trans only draws (tested: digests equal with it skipped on one machine).
        constexpr uint32_t kWheelTrans = 0x41E824u, kWheelTransFn = 0x146328u, kEmptyFn = 0x13E2F8u;
        bool g_wheelHidden = false;
        void hideOthersWheel()
        {
            const int me = netplay::localPlayer();
            if (!me || rd32(kWheelTrans) != kWheelTransFn)
                return;
            const bool p2Wheel = g_leads || (g_p2 && isGene(g_p2) && g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F4] == 0 &&
                                             g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F5] == 0x2B);
            if ((p2Wheel ? 2 : 1) == me)
                return;
            wr32(kWheelTrans, kEmptyFn);
            g_wheelHidden = true;
        }

        // The floating button prompt (cCockActButton at *0x3BD6E8 + 0x1380) shows the unit the loop looked at: func_1F7680
        // sets its +0x94 bit 0 (cleared at the loop's start, func_1F75B0), and its trans (0x13C168) draws only with it set.
        // Whose prompt it is: that unit's owner (1, 2, or 3 for both; 0 none).
        constexpr uint32_t kActPromptPtr = 0x3BD6E8u;
        uint32_t actPrompt() { return rd32(kActPromptPtr) ? rd32(kActPromptPtr) + 0x1380u : 0u; }
        uint8_t g_promptFor = 0;

        // Online a button prompt of the other player only (his stick to wiggle free while he is held, his stomp) is not
        // drawn on this machine: its shown bit off for the drawing, back after (drawEnd). The trans only draws.
        uint32_t g_promptHidden = 0;
        void hideOthersPrompt()
        {
            const int me = netplay::localPlayer();
            const uint32_t prompt = actPrompt();
            if (!me || !prompt || (g_promptFor != 1u && g_promptFor != 2u) || g_promptFor == me || !(g_ram[(prompt + 0x94u) & PS2_RAM_MASK] & 1u))
                return;
            g_ram[(prompt + 0x94u) & PS2_RAM_MASK] &= 0xFEu;
            g_promptHidden = prompt;
        }

        constexpr uint32_t kRndState = 0x747B10u;                                  // Rnd (0x31CEF8): GameWork +0x670
        constexpr uint32_t kTwisterIndex = 0x3C3D08u, kTwisterState = 0x754250u; // irand / fRand0_1's twister
        constexpr uint32_t kTwisterBytes = 624u * 4u;

        // A close-up is the parts camera (flags 0x40, at manager +0x920; cCamManager_setPartsCamera, then
        // cPartsCamera_SetParts stores what it shows at +0x360): a Gene's own (func_00124EC0, a special) or an enemy's
        // (func_0025FA18 and others: a grab, the player held and mashing the stick to get free). It is about that Gene, or
        // about the Gene nearest that enemy.
        constexpr uint32_t kPartsCam = 0x463970u, kCurCam = 0x5CAFF0u, kPlayerCam = 0x463050u;
        uint32_t closeUpGene()
        {
            const uint32_t p1 = player1(), shown = rd32(kPartsCam + 0x360u);
            if (rd32(kCamFlags) != 0x40u || !shown || !isGene(p1) || !g_p2 || !isGene(g_p2))
                return 0;
            if (shown == p1 || shown == g_p2)
                return shown;
            return dist2(shown, p1) <= dist2(shown, g_p2) ? p1 : g_p2;
        }
        std::chrono::steady_clock::time_point g_drawStart; // drawBegin, for drawEnd's timing
        uint32_t g_curCamKept = 0; // the game's current-camera pointer, while a kept view's pass points it at the player camera

        void drawBegin(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool view = ownView();
            if (!view && !netplay::localPlayer())
                return;
            camSave(g_gameCam);
            g_drawSwap = true;
            g_drawStart = std::chrono::steady_clock::now();
            static uint32_t lastFlags = ~0u, lastCam = ~0u;
            if (rd32(kCamFlags) != lastFlags || rd32(0x5CAFF0u) != lastCam)
            {
                lastFlags = rd32(kCamFlags);
                lastCam = rd32(0x5CAFF0u);
                KM_INFO(Game, "coop: camera flags 0x" << std::hex << lastFlags << ", camera 0x" << lastCam << ", manager 0x" << g_camManager);
            }
            const uint32_t p1 = player1();
            hideOthersWheel();
            hideOthersPrompt();
            // Not while the game's camera is not updated (flags +0x1028 bit 4: cCamManager_update skips cCamera_move; seen
            // 0x1 = the player camera 0x463050, 0x40 = the camera at 0x463970, 0x4 = the one at 0x463580), not without
            // P2, and not across a cut (the game's look point jumped): the view starts again from the game's camera.
            static float lastLook[3] = {};
            float look[3];
            std::memcpy(look, g_ram + kCamLook, 12);
            const float jx = look[0] - lastLook[0], jy = look[1] - lastLook[1], jz = look[2] - lastLook[2];
            std::memcpy(lastLook, look, 12);
            // A close-up on the other player (he is held, he throws): this machine keeps its own player camera, from the
            // last frame it had one, with the manager's flags and current camera as they were then (the player camera).
            const uint32_t mine = view ? g_p2 : p1, closeUp = closeUpGene();
            const bool keep = closeUp && closeUp != mine && g_viewValid && g_camManager && !g_swapped && !g_retargeted;
            static bool lastKeep = false;
            if (keep != lastKeep)
                KM_INFO(Game, "coop: " << (keep ? "own view kept during a close-up on player " : "close-up view ends")
                                       << (keep ? (closeUp == g_p2 ? "2" : "1") : ""));
            lastKeep = keep;
            if (!view) // P1's machine: the game's camera is his own; kept through a close-up on P2
            {
                if (!keep)
                {
                    g_viewValid = rd32(kCamFlags) == 1u && jx * jx + jy * jy + jz * jz <= 4.0f * 4.0f;
                    if (g_viewValid)
                        std::memcpy(g_viewCam, g_gameCam, kCamBytes);
                    return;
                }
            }
            // Only the plain player camera (flags 0x1) or a kept view: otherwise a close-up (a stomp, a grab, a throw) is
            // the game's own camera, which turned blue on P2's machine when its update ran for P2.
            else if (!keep && (!g_camManager || rd32(kCamFlags) != 1u || !g_p2 || !isGene(g_p2) || !isGene(p1) || g_swapped ||
                               g_retargeted || jx * jx + jy * jy + jz * jz > 4.0f * 4.0f))
            {
                g_viewValid = false;
                return;
            }
            if (g_viewValid)
                camLoad(g_viewCam);
            if (keep)
            {
                g_curCamKept = rd32(kCurCam);
                wr32(kCurCam, kPlayerCam);
            }
            // P2's position in P1's for the update, as the shared camera's midpoint (cameraBegin); swapping the player
            // pointer (kPlayerObj) did not move it.
            // P2 is also "the player" (his facing +0x15F0 and state: the camera stays behind him, as P1's in single
            // player); both Genes are put back as they were, whatever the pass touched.
            const uint32_t a = rd32(p1 + 0xF0u), b = rd32(g_p2 + 0xF0u);
            static std::vector<uint8_t> keep1, keep2;
            constexpr uint32_t kGeneKeep = 0x1800u;
            keep1.assign(g_ram + (p1 & PS2_RAM_MASK), g_ram + (p1 & PS2_RAM_MASK) + kGeneKeep);
            keep2.assign(g_ram + (g_p2 & PS2_RAM_MASK), g_ram + (g_p2 & PS2_RAM_MASK) + kGeneKeep);
            uint8_t p1Pos[16];
            std::memcpy(p1Pos, g_ram + (a & PS2_RAM_MASK), 16);
            if (view)
                std::memcpy(g_ram + (a & PS2_RAM_MASK), g_ram + (b & PS2_RAM_MASK), 12);
            const uint32_t player = rd32(kPlayerObj);
            wr32(kPlayerObj, mine);
            // The random generators as they were: cPlCamera_update draws from Rnd (0x31CEF8, state GameWork +0x670), so
            // the extra update moved it on this machine only, and Motion_seq_ctr then gave a new enemy another start
            // phase (the r600 desync, 2026-12-11). The twister too, in case a camera mode rolls it.
            const uint32_t rnd = rd32(kRndState);
            static std::vector<uint8_t> twister;
            twister.assign(g_ram + kTwisterState, g_ram + kTwisterState + kTwisterBytes);
            const uint32_t twisterIndex = rd32(kTwisterIndex);
            g_viewPass = true;
            const auto passStart = std::chrono::steady_clock::now();
            callGuest(g_ram, ctx, runtime, kCamUpdate, {g_camManager});
            if (const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - passStart).count(); ms >= 20)
                KM_INFO(Game, "coop: own view's camera update took " << ms << " ms");
            g_viewPass = false;
            wr32(kRndState, rnd);
            std::memcpy(g_ram + kTwisterState, twister.data(), kTwisterBytes);
            wr32(kTwisterIndex, twisterIndex);
            wr32(kPlayerObj, player);
            std::memcpy(g_ram + (a & PS2_RAM_MASK), p1Pos, 16);
            std::memcpy(g_ram + (p1 & PS2_RAM_MASK), keep1.data(), kGeneKeep);
            std::memcpy(g_ram + (g_p2 & PS2_RAM_MASK), keep2.data(), kGeneKeep);
            camSave(g_viewCam);
            g_viewValid = true;
        }

        // What the drawing writes back reaches the game: cModel_Trans clears +0x250 bit 0x200000 on the models it draws
        // (cWorldLight_Move sets it each frame), and func_00319520 / func_00318B58 (from Move) skip cModel_calcParts, the
        // skeleton's parts, while it is set. With each machine's own view a model on one picture only had its parts on
        // one machine. Online the bit is cleared before those tests: every model's parts, on both machines.
        void partsAlways(uint32_t model)
        {
            if (netplay::localPlayer() && model)
                wr32(model + 0x250u, rd32(model + 0x250u) & ~0x200000u);
        }
        void partsS1(uint8_t *, R5900Context *ctx, PS2Runtime *) { partsAlways(GPR_U32(ctx, 17)); }
        void partsS4(uint8_t *, R5900Context *ctx, PS2Runtime *) { partsAlways(GPR_U32(ctx, 20)); }

        void drawEnd(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (g_promptHidden)
            {
                g_ram[(g_promptHidden + 0x94u) & PS2_RAM_MASK] |= 1u;
                g_promptHidden = 0;
            }
            if (g_wheelHidden)
            {
                wr32(kWheelTrans, kWheelTransFn);
                g_wheelHidden = false;
            }
            if (!g_drawSwap)
                return;
            // Online: a slow drawing here (Trans) holds the other machine up too (it waits for this one's input).
            if (const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_drawStart).count(); ms >= 50)
                KM_INFO(Game, "coop: drawing took " << ms << " ms");
            camLoad(g_gameCam);
            if (g_curCamKept)
            {
                wr32(kCurCam, g_curCamKept);
                g_curCamKept = 0;
            }
            g_drawSwap = false;
        }

        // Gene's move writes his hp into the save data every frame (func_00108AB0 0x10988C: cCoreSave_setVital, data +0x84;
        // max +0x80), which the HUD and the continue screen read. Around P2's move it is put back, so it stays P1's.
        constexpr uint32_t kCoreSave = 0x569B70u; // D_00569B70: cCoreSave, +0 -> the save data
        uint32_t coreData() { return rd32(kCoreSave); }
        uint32_t player1() { return g_leads ? g_leadP1 : rd32(kPlayerObj); } // P1's Gene, also while P2 leads

        // ---- Player 2's own player data --------------------------------------------------------------------------------
        // The save record (cCoreSave.h) keeps the player's things beside the story's. These fields are each player's own;
        // P2's live in g_p2Data (at their record offsets) and are put into the record while it is P2's turn: his move,
        // his bar, a menu he controls. Everything else (story flags, stage items, spawn, casino tickets...) is shared.
        //   0x020 gold | 0x070 upgradeLv[4], vitalMax, vital | 0x08A comboST | 0x098 reelSlot[10] | 0x0A8 godItem[6]
        //   0x0B0 skill[0x80], godReel, stock[0x20], vitalItemNum, tensionItemNum, reelItemNum | 0x1B0 combo[6]
        struct Range
        {
            uint32_t from, size;
        };
        constexpr Range kPlayerFields[] = {{0x20u, 4u},   {0x70u, 0x18u}, {0x8Au, 1u},     {0x98u, 10u},
                                           {0xA8u, 6u},   {0xB0u, 0xA7u}, {0x1B0u, 0xD8u}};
        constexpr uint32_t kDataEnd = 0x288u;
        // The God Hand (tension) gauge, cHeatSys at 0x5CB000 (0x18 bytes: max, cur, floor, threshold, mode, lv), is one
        // global: in co-op each player has his own, swapped with the record's fields (P2's in g_p2Heat while P1's is live).
        constexpr uint32_t kHeat = 0x5CB000u, kHeatSize = 0x18u, kHeatAdd = 0x2A9978u;
        uint8_t g_p2Heat[kHeatSize] = {};
        uint8_t g_p2Data[kDataEnd] = {}; // the fields of whichever player is not in the record
        bool g_p2DataReady = false;
        uint32_t g_testDown = 0; // testHoldDown
        struct TestPlace { int player = 0; float x = 0, z = 0, yaw = 1e9f; } g_testPlace; // testPlace, done in a Gene's move
        int g_testCloseUp = 0;            // testCloseUp: the player still to get it (run in the next Gene move)
        uint32_t g_testCloseUpFrames = 0; // then the frames left until the player camera is back
        // Online both machines take player 2's data from the host's coop_p2.dat as it was in the state the host sent
        // (kamite.coop), not from their own file: the join's PC has other values or none, and the host's may change.
        std::vector<uint8_t> g_hostP2File;
        bool g_hostP2FileSet = false;
        int g_live = 1;                  // whose fields are in the record now

        void swapFields(uint32_t data)
        {
            for (const Range &r : kPlayerFields)
            {
                uint8_t tmp[0xD8];
                uint8_t *live = g_ram + ((data + r.from) & PS2_RAM_MASK);
                std::memcpy(tmp, live, r.size);
                std::memcpy(live, g_p2Data + r.from, r.size);
                std::memcpy(g_p2Data + r.from, tmp, r.size);
            }
            uint8_t tmp[kHeatSize];
            std::memcpy(tmp, g_ram + kHeat, kHeatSize);
            std::memcpy(g_ram + kHeat, g_p2Heat, kHeatSize);
            std::memcpy(g_p2Heat, tmp, kHeatSize);
        }

        // The 6 orb slots (godItem, +0xA8) and the slot count (+0x156): "a b c d e f /n", from guest or host memory.
        std::string orbs(uint32_t guest, const uint8_t *host)
        {
            if (!guest && !host)
                return "-";
            std::ostringstream s;
            for (uint32_t i = 0; i < 6u; ++i)
                s << int(host ? host[i] : g_ram[(guest + i) & PS2_RAM_MASK]) << (i < 5u ? "," : "");
            s << "/" << int(host ? host[0x156 - 0xA8] : g_ram[(guest + 0x156u - 0xA8u) & PS2_RAM_MASK]);
            return s.str();
        }

        // Make `who`'s fields the record's; returns whose they were (to put back).
        int setLive(int who)
        {
            const int was = g_live;
            const uint32_t data = coreData();
            if (who != g_live && data && g_p2DataReady)
            {
                swapFields(data);
                g_live = who;
            }
            return was;
        }

        std::filesystem::path p2DataPath() { return paths::home() / "coop_p2.dat"; }

        // P2's fields to coop_p2.dat (with P1's in the record), so his purchases outlive the session. The game's own
        // saves keep P1's only.
        void saveP2Data()
        {
            if (!g_p2DataReady || g_live != 1 || netplay::localPlayer() == 2) // online, P2's data is the host's to keep
                return;
            std::ofstream out(p2DataPath(), std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(g_p2Data), kDataEnd);
            const uint32_t p1Gold = rd32(coreData() + 0x20u); // P1's gold then: P2's is kept as a difference to it
            out.write(reinterpret_cast<const char *>(&p1Gold), 4);
        }

        // First player 2 of the session: his fields from coop_p2.dat, or a copy of P1's (a fresh P2 starts as P1 is).
        void initP2Data()
        {
            if (g_p2DataReady || !coreData())
                return;
            const uint32_t data = coreData();
            std::stringstream in;
            const bool fromState = g_hostP2FileSet && netplay::localPlayer() != 0;
            if (fromState)
                in.write(reinterpret_cast<const char *>(g_hostP2File.data()), static_cast<std::streamsize>(g_hostP2File.size()));
            else
                in << std::ifstream(p2DataPath(), std::ios::binary).rdbuf();
            uint8_t file[kDataEnd + 4];
            if (in.read(reinterpret_cast<char *>(file), kDataEnd) && in.gcount() == kDataEnd)
            {
                std::memcpy(g_p2Data, file, kDataEnd);
                // Gold: P1's save may be another one than when the file was written (a new game, an older save):
                // P2 gets P1's gold now plus the difference he had then (none known: the same as P1).
                int32_t p2Then, p1Then = 0, p1Now = static_cast<int32_t>(rd32(data + 0x20u));
                std::memcpy(&p2Then, g_p2Data + 0x20u, 4);
                const bool known = in.read(reinterpret_cast<char *>(&p1Then), 4) && in.gcount() == 4;
                const int32_t gold = std::clamp<int32_t>(p1Now + (known ? p2Then - p1Then : 0), 0, 999999);
                std::memcpy(g_p2Data + 0x20u, &gold, 4);
                std::memcpy(g_p2Data + 0x84u, g_p2Data + 0x80u, 4); // a new session starts with full vital (the file keeps the last)
                KM_INFO(Game, "coop: player 2's data from " << (fromState ? std::string("the host's state") : p2DataPath().string())
                                                            << " (gold " << gold << ")");
            }
            else
            {
                for (const Range &r : kPlayerFields)
                    std::memcpy(g_p2Data + r.from, g_ram + ((data + r.from) & PS2_RAM_MASK), r.size);
                KM_INFO(Game, "coop: player 2's data starts as a copy of player 1's");
            }
            std::memcpy(g_p2Heat, g_ram + kHeat, kHeatSize); // P2's gauge starts as P1's is now
            g_p2DataReady = true;
            g_live = 1;
        }

        // A gain for the Gene an enemy is after (an enemy's hit code runs with playerObj = its target, coop beforeMove)
        // goes to that Gene's gauge: hook at cHeatSys_AddHeatGage's entry. The gain is made on the other gauge by a
        // call of its own and the game's call then adds 0.
        // shortcut: credits the enemy's target, not who hit it; fine while players fight their own enemies.
        bool g_inHeat = false;
        void heatAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_inHeat || !g_p2DataReady || !g_p2 || GPR_U32(ctx, 4) != kHeat)
                return;
            const bool forP2 = rd32(kPlayerObj) == g_p2;
            if (forP2 == (g_live == 2))
                return; // the live gauge is that player's already
            auto swapHeat = [] {
                uint8_t tmp[kHeatSize];
                std::memcpy(tmp, g_ram + kHeat, kHeatSize);
                std::memcpy(g_ram + kHeat, g_p2Heat, kHeatSize);
                std::memcpy(g_p2Heat, tmp, kHeatSize);
            };
            swapHeat();
            g_inHeat = true;
            callGuest(rdram, ctx, runtime, kHeatAdd, {GPR_U32(ctx, 4), GPR_U32(ctx, 5)}); // f12, the gain, as given
            g_inHeat = false;
            swapHeat();
            ctx->f[12] = 0.0f;
            static uint32_t moved = 0;
            if (++moved % 20u == 1u)
                KM_INFO(Game, "coop: tension gain for player " << (forP2 ? 2 : 1) << " on his own gauge (" << moved << ")");
        }

        // Techniques and god reels one player gets (a scroll, a shop) are the other's too: an owned skill (-1 = not owned)
        // fills the other's unowned one, at its level; god reels are or-ed. Each frame, between the record and g_p2Data.
        void shareSkills()
        {
            const uint32_t data = coreData();
            if (!data || !g_p2DataReady)
                return;
            int8_t *rec = reinterpret_cast<int8_t *>(g_ram + ((data + 0xB0u) & PS2_RAM_MASK));
            int8_t *other = reinterpret_cast<int8_t *>(g_p2Data + 0xB0u);
            for (int i = 0; i < 0x80; ++i)
            {
                if (rec[i] < 0 && other[i] >= 0)
                    rec[i] = other[i];
                else if (other[i] < 0 && rec[i] >= 0)
                    other[i] = rec[i];
            }
            uint32_t reels;
            std::memcpy(&reels, g_p2Data + 0x130u, 4);
            reels |= rd32(data + 0x130u);
            std::memcpy(g_p2Data + 0x130u, &reels, 4);
            wr32(data + 0x130u, reels);
        }

        // P2 dead last time (a continue): back to full vital, as the game gives P1.
        void fullVitalIfDead()
        {
            int32_t vital;
            std::memcpy(&vital, g_p2Data + 0x84u, 4);
            if (g_p2DataReady && g_live == 1 && vital <= 0)
                std::memcpy(g_p2Data + 0x84u, g_p2Data + 0x80u, 4);
        }

        // cCoreSave_addGold (0x1FA750, a0 = the cCoreSave, a1 = the amount): money picked up goes to both wallets (the
        // record's and the other player's); the casino's and the coliseum's payouts only to the player playing them.
        void addGoldBoth(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            if (!g_p2DataReady)
                return;
            const uint32_t ra = GPR_U32(ctx, 31);
            if ((ra >= 0x1D0000u && ra < 0x1EA000u) || (ra >= 0x1EF180u && ra < 0x1EF800u))
                return; // BlackJack, Poker, slots, bet screens (0x1D0000..0x1E9FFF); ColiseumBattle_StepResult
            const int32_t amount = static_cast<int32_t>(GPR_U32(ctx, 5));
            if (amount <= 0)
                return;
            int32_t gold;
            std::memcpy(&gold, g_p2Data + 0x20u, 4);
            gold = std::min<int32_t>(999999, gold + amount); // CORESAVE_GOLD_MAX
            std::memcpy(g_p2Data + 0x20u, &gold, 4);
        }

        // ---- The roulette for player 2 -----------------------------------------------------------------------------------
        // Gene's roulette state builds the wheel's list (func_00125048) in his own move, but the wheel (cCockRoulette move,
        // func_00145238) is a cockpit widget: it runs after the moves with P1's pad and data. Whoever built the list last
        // owns the wheel; for P2 its move runs with his pad, his data and him as "the player".
        // shortcut: one wheel for both; if both players open it at once the last one owns it.
        bool g_rouletteP2 = false;
        bool g_rouletteSwapped = false;
        int g_rouletteLive = 1;
        uint32_t g_roulettePlayer = 0;

        void rouletteList(uint8_t *, R5900Context *, PS2Runtime *) { g_rouletteP2 = g_swapped; }

        void rouletteBegin(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (!g_rouletteP2 || g_rouletteSwapped || !g_p2 || !isGene(g_p2) || g_swapped)
                return;
            g_rouletteLive = setLive(2);
            swapPads();
            g_roulettePlayer = rd32(kPlayerObj);
            wr32(kPlayerObj, g_p2);
            g_rouletteSwapped = true;
        }

        void rouletteEnd(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (!g_rouletteSwapped)
                return;
            wr32(kPlayerObj, g_roulettePlayer);
            swapPads();
            setLive(g_rouletteLive);
            g_rouletteSwapped = false;
        }

        // The roulette's pick is carried out by the action-button update (func_001F7360, from cScenario_moveFrame after
        // the moves): its unit asks "the player" (Getplayer, playerObj) whether he can take it and reads player 1's
        // command word (GameWork +0x1A0). While P2's Gene is in the roulette (phase 0x2B) that update runs with him as
        // the player, his pad and his data, so his pick fires for him (case coop39: P2 reached the same end state as P1
        // and nothing started).
        // shortcut: P1's own button prompts (e.g. a Suplex) in those frames see P2; fine while P2's wheel is up.
        bool g_actionSwapped = false;
        int g_actionLive = 1;
        uint32_t g_actionPlayer = 0;

        // A game P2 starts with an action (a casino table: no cSubScr, the game stops the player, STP_PL, until it ends)
        // is his like a menu: his pad in P1's slots and his data live (his gold bets and wins) while the player is stopped.
        int g_p2Act = 0;      // frames left since an action unit of P2's alone ran (actionDone)
        int g_p2PressedUnit = -1; // the unit the loop is running for P2 with his button down (actionUnit; the game
                                  // clears the command bits it used, so actionDone cannot ask them any more)
        bool g_p2Game = false; // that game is running
        uint8_t g_unitsVisited = 0; // units func_001F7360's loop reached this frame (bit per unit)
        int g_lastUnit = -1;        // the last of them: the one it fired when it ends at func_001F75D0

        void actionBegin(uint8_t *, R5900Context *, PS2Runtime *)
        {
            g_unitsVisited = 0;
            g_lastUnit = -1;
            if (g_actionSwapped || g_swapped || g_retargeted || g_rouletteSwapped || !g_p2 || !isGene(g_p2))
                return;
            const uint8_t *g = g_ram + (g_p2 & PS2_RAM_MASK);
            if (g[0x2F4] != 0 || g[0x2F5] != 0x2B)
                return;
            g_actionLive = setLive(2);
            swapPads();
            g_actionPlayer = rd32(kPlayerObj);
            wr32(kPlayerObj, g_p2);
            g_actionSwapped = true;
        }

        constexpr uint32_t kActionMgr = 0x568288u, kStompCallback = 0x2DBCA0u;

        // Action buttons for both players (stomp, carry, pick up, a door...): whatever offers an action (Gene's chooser in
        // his move, a prop in its move with playerObj = the nearer Gene) sets a unit while "the player" is the Gene it is
        // for; the update (func_001F7360) asks "the player" and reads player 1's command word for every unit. Each unit
        // remembers who it was offered to this frame (hook in cActionButton_set), and the update handles a unit offered
        // to P2 only with P2 as the player, his pad and data (hook at the unit loop's head; back at the next unit and at
        // func_001F75D0 after the loop). Offered to both: P2's if he pressed its button and P1 did not.
        uint8_t g_unitOwners[8] = {}; // bit 0 P1, bit 1 P2
        bool g_unitSwapped = false;
        int g_unitLive = 1;
        uint32_t g_unitPlayer = 0;
        constexpr uint32_t kCommandWord = work::kAddress + 0x1A0u; // P1's pad record command bits (func_001F6FA8)

        int unitIndex(uint32_t unit)
        {
            const uint32_t first = kActionMgr + 0x104u;
            if (unit < first || (unit - first) % 0x44u != 0u || (unit - first) / 0x44u >= 8u)
                return -1;
            return static_cast<int>((unit - first) / 0x44u);
        }
        bool buttonIn(uint64_t command, uint32_t button) // func_001F6FA8: button 0 = bit 35, 1..3 = bits 32..34
        {
            const int bit = button == 0u ? 35 : (button <= 3u ? 31 + static_cast<int>(button) : -1);
            return bit >= 0 && (command & (uint64_t(1) << bit)) != 0;
        }

        void actionSet(uint8_t *, R5900Context *ctx, PS2Runtime *) // 0x1F78A8: $v1 = the unit, $s0 = the manager
        {
            if (GPR_U32(ctx, 16) != kActionMgr)
                return;
            const int i = unitIndex(GPR_U32(ctx, 3));
            if (i >= 0)
                g_unitOwners[i] |= (g_p2 && rd32(kPlayerObj) == g_p2) ? 2u : 1u;
            static std::unordered_map<uint32_t, bool> seen; // log: each kind of offer once, with who offers it
            if (const uint32_t kind = GPR_U32(ctx, 17); !seen[kind])
            {
                seen[kind] = true;
                KM_INFO(Game, "coop: action offer kind " << kind << " (button " << GPR_U32(ctx, 18) << ", callback 0x" << std::hex << GPR_U32(ctx, 20)
                                                         << ") from 0x" << rd32(GPR_U32(ctx, 29)) << " (its caller 0x" << rd32(GPR_U32(ctx, 29) + 0x80u + 0x0u) << " / 0x" << rd32(GPR_U32(ctx, 29) + 0xB0u) << "), player 0x" << rd32(kPlayerObj));
            }
        }

        void unitRestore()
        {
            if (!g_unitSwapped)
                return;
            wr32(kPlayerObj, g_unitPlayer);
            swapPads();
            setLive(g_unitLive);
            g_unitSwapped = false;
        }

        void actionUnit(uint8_t *, R5900Context *ctx, PS2Runtime *) // 0x1F73F8: $s0 = the unit, $s2 = the manager
        {
            unitRestore();
            if (GPR_U32(ctx, 18) == kActionMgr)
                if (const int v = unitIndex(GPR_U32(ctx, 16)); v >= 0)
                {
                    g_unitsVisited |= uint8_t(1u << v);
                    g_lastUnit = v;
                }
            if (g_actionSwapped || GPR_U32(ctx, 18) != kActionMgr || !g_p2 || !isGene(g_p2) || hp(g_p2) <= 0 || screenOpen())
                return;
            const uint32_t unit = GPR_U32(ctx, 16);
            const int i = unitIndex(unit);
            if (i >= 0 && rd32(unit + 0x10u) == kStompCallback) // log: who the stomp is offered to, as it changes
            {
                static uint32_t lastOffer = 0;
                const uint32_t offer = g_unitOwners[i] | rd32(unit + 0x14u) << 4;
                if (offer != lastOffer)
                    KM_INFO(Game, "coop: stomp on 0x" << std::hex << rd32(unit + 0x14u) << " offered to" << ((g_unitOwners[i] & 1u) ? " p1" : "")
                                                     << ((g_unitOwners[i] & 2u) ? " p2" : ""));
                lastOffer = offer;
            }
            if (i < 0 || !(g_unitOwners[i] & 2u))
                return;
            if (g_unitOwners[i] & 1u)
            {
                uint64_t p1, p2;
                std::memcpy(&p1, g_ram + kCommandWord, 8);
                std::memcpy(&p2, g_p2Rec + (0x1A0u - kPadRec), 8);
                const uint32_t button = rd32(unit + 0x20u);
                if (!buttonIn(p2, button) || buttonIn(p1, button))
                    return;
            }
            {
                uint64_t command;
                std::memcpy(&command, g_p2Rec + (0x1A0u - kPadRec), 8);
                g_p2PressedUnit = buttonIn(command, rd32(unit + 0x20u)) ? i : -1;
            }
            g_unitLive = setLive(2);
            swapPads();
            g_unitPlayer = rd32(kPlayerObj);
            wr32(kPlayerObj, g_p2);
            g_unitSwapped = true;
            static uint32_t lastCallback = 0; // log: each new action once in a row
            if (rd32(unit + 0x10u) != lastCallback)
            {
                lastCallback = rd32(unit + 0x10u);
                KM_INFO(Game, "coop: action button unit (kind " << rd32(unit + 0x1Cu) << ", callback 0x" << std::hex << lastCallback
                                                                << ") runs for player 2");
            }
        }

        // After the unit loop, each frame (actionEnd; also actionDone).
        void afterUnits(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            unitRestore();
            // A unit no longer up forgets who it was offered to (func_001F75D0, which cleared them all, runs only now and then).
            for (int i = 0; i < 8; ++i)
                if (rd32(kActionMgr + 0x104u + 0x44u * static_cast<uint32_t>(i) + 0x0Cu) != 1u)
                    g_unitOwners[i] = 0;
        }

        // One unit per frame: func_001F7360's loop ends at the first unit that is up and valid (func_1F7050), pressed or
        // not, at func_001F75D0, which resets the units. With both players offered something (both beside a downed
        // enemy, a grab, a box...) the other player's unit was never looked at and his press went nowhere. Such a unit
        // of the other player alone, whose button he pressed, runs here before that reset, with him as "the player"
        // (his pad and data for P2), as the loop runs a mode 0 unit. Not a stomp he is already in (phase 0x11).
        constexpr uint32_t kUnitValid = 0x1F7050u;
        void sameFrameUnits(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int fired = g_lastUnit;
            if (fired < 0 || !g_p2 || !isGene(g_p2) || screenOpen() || g_actionSwapped)
                return;
            const uint8_t firedOwner = g_unitOwners[fired];
            for (int i = 0; i < 8; ++i)
            {
                const uint32_t unit = kActionMgr + 0x104u + 0x44u * static_cast<uint32_t>(i);
                const uint8_t owner = g_unitOwners[i];
                if ((g_unitsVisited >> i & 1u) || (owner != 1u && owner != 2u) || (firedOwner & owner) || rd32(unit + 0x0Cu) != 1u ||
                    rd32(unit + 0x1Cu) == 0x31u || rd32(unit + 0x24u) != 0u || rd32(unit + 0x10u) == 0u)
                    continue;
                const uint32_t who = owner == 2u ? g_p2 : player1();
                uint64_t command;
                std::memcpy(&command, owner == 2u ? g_p2Rec + (0x1A0u - kPadRec) : g_ram + kCommandWord, 8);
                const uint8_t *g = g_ram + (who & PS2_RAM_MASK);
                if (!isGene(who) || hp(who) <= 0 || !buttonIn(command, rd32(unit + 0x20u)) ||
                    (rd32(unit + 0x10u) == kStompCallback && g[0x2F4] == 0 && g[0x2F5] == 0x11))
                    continue;
                const uint32_t player = rd32(kPlayerObj);
                const int live = owner == 2u ? setLive(2) : g_live;
                if (owner == 2u)
                    swapPads();
                wr32(kPlayerObj, who);
                if (callGuest(rdram, ctx, runtime, kUnitValid, {unit}) != 0u)
                {
                    callGuest(rdram, ctx, runtime, rd32(unit + 0x10u), {rd32(unit + 0x14u)});
                    if (owner == 2u)
                        g_p2Act = 120; // the table fades in first (well over 15 frames)
                    KM_INFO(Game, "coop: player " << int(owner) << "'s action (kind " << rd32(unit + 0x1Cu) << ", callback 0x" << std::hex
                                                  << rd32(unit + 0x10u) << ") runs beside the other's unit");
                }
                wr32(kPlayerObj, player);
                if (owner == 2u)
                    swapPads();
                setLive(live);
            }
        }

        void actionDone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // func_001F75D0's entry: after the unit loop
        {
            unitRestore();
            if (g_lastUnit >= 0 && g_lastUnit == g_p2PressedUnit) // P2's own unit, run with his button down: his action
                g_p2Act = 120;                                     // (the table fades in first: well over 15 frames)
            g_p2PressedUnit = -1;
            {
                const uint32_t prompt = actPrompt();
                const uint8_t was = g_promptFor;
                g_promptFor = (g_lastUnit >= 0 && prompt && (g_ram[(prompt + 0x94u) & PS2_RAM_MASK] & 1u)) ? g_unitOwners[g_lastUnit] : 0u;
                if (g_promptFor != was && g_promptFor && g_p2)
                    KM_INFO(Game, "coop: button prompt (kind " << rd32(kActionMgr + 0x104u + 0x44u * static_cast<uint32_t>(g_lastUnit) + 0x1Cu)
                                                               << ") for " << (g_promptFor == 3 ? "both players" : g_promptFor == 2 ? "player 2" : "player 1"));
            }
            sameFrameUnits(rdram, ctx, runtime);
            afterUnits(rdram, ctx, runtime);
            std::memset(g_unitOwners, 0, sizeof(g_unitOwners)); // offered again by the next frame's moves
        }

        void actionRestore()
        {
            if (!g_actionSwapped)
                return;
            wr32(kPlayerObj, g_actionPlayer);
            swapPads();
            setLive(g_actionLive);
            g_actionSwapped = false;
        }

        void actionEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            afterUnits(rdram, ctx, runtime);
            actionRestore();
        }

        // The casino's games (blackjack, poker...) are offered by the room, not by the staff: R001Move (the room DLL r001,
        // 0x7997C0, from cScenario_move's jalr at 0x2C37C0) asks cSceAtManager_isHit (0x2C2A98, mode 0: the area unit's
        // +0x50 bit 31) for each table's area and offers the game to "the player". Those bits are worked out for P1 only
        // (func_2C1AE0 from func_2C14F8, before the room's Move), so P2 was never offered a game. After the room's Move a
        // second pass runs it with P2 as the player (his data live, his pad): each area's bit 31 says whether P2 stands in
        // it (cSceAtManager_AtHitCheckNo 0x2C2F08 with his position) for that pass only, then back. Only this room:
        // doors and events (the same areas elsewhere) stay P1's.
        // shortcut: the pass also writes the room's "which table" bytes (*0x79AF00), so with both at different tables the
        // last pass (P2's) wins for both; per player only if that shows up in play.
        constexpr uint32_t kCasinoMove = 0x7997C0u, kSceAtManager = 0x5FEA60u, kAtGetUnit = 0x2C3118u, kAtHitCheckNo = 0x2C2F08u;
        bool g_roomPass = false;
        void roomMoveDone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // func_002D5358 entry; $s0 = the scenario
        {
            if (GPR_U32(ctx, 31) != 0x2C37D0u) // only cScenario_move's call right after the room's Move
                return;
            const uint32_t p1 = player1();
            if (g_roomPass || !g_p2 || !isGene(g_p2) || !isGene(p1) || hp(g_p2) <= 0 || screenOpen() || g_actionSwapped)
                return;
            const uint32_t scenario = GPR_U32(ctx, 16), room = rd32(scenario + 0xD4u);
            if (!room || rd32(room + 0xCu) != kCasinoMove || !runtime->hasFunction(kCasinoMove))
                return;
            const uint32_t pos = callVirtual(rdram, ctx, runtime, g_p2, 0x68u, {});
            if (!pos)
                return;
            const uint32_t sp = GPR_U32(ctx, 29), vec = (sp - 0x100u) & ~0xFu;
            std::memcpy(g_ram + (vec & PS2_RAM_MASK), g_ram + (pos & PS2_RAM_MASK), 16);
            SET_GPR_U32(ctx, 29, vec - 0x40u);
            std::vector<std::pair<uint32_t, uint32_t>> saved; // area unit +0x50, as it was
            for (uint32_t id = 0; id < 64u; ++id)
            {
                const uint32_t unit = callGuest(rdram, ctx, runtime, kAtGetUnit, {kSceAtManager, id});
                if (!unit)
                    continue;
                const uint32_t bits = rd32(unit + 0x50u);
                saved.emplace_back(unit, bits);
                const bool in = callGuest(rdram, ctx, runtime, kAtHitCheckNo, {kSceAtManager, vec, id}) != 0u;
                wr32(unit + 0x50u, in ? (bits | 0x80000000u) : (bits & 0x7FFFFFFFu));
            }
            const uint32_t player = rd32(kPlayerObj);
            const int live = setLive(2);
            swapPads();
            wr32(kPlayerObj, g_p2);
            g_roomPass = true;
            callGuest(rdram, ctx, runtime, kCasinoMove, {});
            g_roomPass = false;
            wr32(kPlayerObj, player);
            swapPads();
            setLive(live);
            for (const auto &[unit, bits] : saved)
                wr32(unit + 0x50u, bits);
            SET_GPR_U32(ctx, 29, sp);
        }

        // ---- Menus for player 2 -----------------------------------------------------------------------------------------
        // The game's menus (pause menu with the techniques screen and the options, shops: cSubScr screens) read player 1's
        // pad and the record. Start on controller 2 in play opens the pause menu for player 2; Select on controller 2
        // while a screen is open hands it to player 2 or back. While player 2 has it, his fields are the record's and his
        // pad is put into player 1's pad slots (block GameWork+0x00, record +0x178) after the pad routine each frame.
        constexpr uint32_t kSubScrPtr = 0x3BD930u, kSubScrKind = 0x48u; // game_layout SubScr: the open screen, -1 = none
        constexpr uint32_t kBtnStart = 0x800u, kBtnSelect = 0x100u;     // pad words: byte 2 << 8 | byte 3, active high
        bool g_menuP2 = false;
        int g_wantMenu = 0; // frames left for a Start from controller 2 to open the menu

        bool screenOpen()
        {
            const uint32_t s = rd32(kSubScrPtr);
            return s && static_cast<int32_t>(rd32(s + kSubScrKind)) != -1;
        }

        void giveMenu(bool p2)
        {
            if (p2 == g_menuP2)
                return;
            g_menuP2 = p2;
            setLive(p2 ? 2 : 1);
            if (!p2)
                saveP2Data();
            KM_INFO(Game, "coop: the menu is player " << (p2 ? 2 : 1) << "'s");
        }

        // Player 2's pad (this frame's block and record) into player 1's slots.
        void padP2IntoP1()
        {
            uint8_t *gw = g_ram + (work::kAddress & PS2_RAM_MASK);
            std::memcpy(gw, gw + kPadBlock, kPadBlock);
            std::memcpy(gw + kPadRec, g_p2Rec, kPadRecSize);
        }

        void p2GameFrame()
        {
            const bool stopped = (rd32(work::kAddress + 0x5D8u) & 0x80000000u) != 0u; // STP_PL
            if (g_p2Act > 0)
                --g_p2Act;
            if (!g_p2Game && g_p2Act > 0 && stopped && !screenOpen() && !g_menuP2 && g_p2 && isGene(g_p2))
            {
                g_p2Game = true;
                g_p2Act = 0;
                setLive(2);
                KM_INFO(Game, "coop: player 2's game (started by his action): his pad and data");
            }
            if (!g_p2Game)
                return;
            if (!stopped || !g_p2 || !isGene(g_p2))
            {
                g_p2Game = false;
                setLive(1);
                saveP2Data();
                KM_INFO(Game, "coop: player 2's game ends");
                return;
            }
            padP2IntoP1();
        }

        void menuFrame()
        {
            p2GameFrame();
            if (g_p2Game)
                return;
            const uint32_t pressed2 = rd32(work::kAddress + kPadBlock + 0x08u); // the pad-2 block's pressed bits
            if (!screenOpen())
            {
                if (g_menuP2)
                    giveMenu(false);
                if (g_wantMenu > 0)
                    --g_wantMenu;
                // Select on controller 2 no longer cycles the camera modes (the owner, 2026-12-02): g_camMode stays 0.
                if (g_p2 && (pressed2 & kBtnStart))
                {
                    padP2IntoP1(); // the game sees controller 2's Start as player 1's: it opens the pause menu
                    g_wantMenu = 15;
                }
                return;
            }
            if (g_wantMenu > 0)
            {
                g_wantMenu = 0;
                giveMenu(true);
            }
            else if (pressed2 & kBtnSelect)
                giveMenu(!g_menuP2);
            if (g_menuP2)
                padP2IntoP1();
        }


        // Player 2's bar: the game's own cCockPlBar, run a second time right after P1's is drawn (hook at 0x143468, s4 =
        // the bar): its move (func_00142060: eases the shown hp, sets the gauge entries) and its trans (func_001430E8:
        // draws), both on P2's own copy of the bar's state (bar +0x80..+0x27F: the fields move keeps at +0x90..+0x270 and
        // its three layouts at +0xE0 / +0x190 / +0x210; the next widget starts at +0x280) and with P2's hp and max in the
        // save data for the calls. P1's state is swapped back after; his own move runs again first thing next frame.
        // hud_layout scales both bars and puts P2's to the right of P1's (barLayout below).
        bool g_barPass2 = false;
        uint32_t g_bars = 0;                   // second-bar passes, for the log
        uint32_t g_p1Shown = 0, g_p2Shown = 0;
        int g_p1Lv = 0, g_p2Lv = 0; // the hp each bar read (+0x94) after its pass, for the log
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
            const int was = setLive(2);
            const uint32_t player = rd32(kPlayerObj);
            wr32(kPlayerObj, g_p2); // his tension and roulette orbs: the bar reads them from "the player"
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
            g_p1Lv = rd16s(bar + 0x17Cu); // the level each bar shows (move: lhu +0x17C vs getGameLevel - 1)
            g_p2Lv = static_cast<int16_t>(g_p2Bar[0x17C - kBarStateFrom] | g_p2Bar[0x17D - kBarStateFrom] << 8);
            wr32(kPlayerObj, player);
            setLive(was);
        }

        // Player 2's money: the gold counter under the minimap (cCockMoney, trans func_00143998) drawn a second time
        // right after P1's (hook at its epilogue 0x143A60, $s2 = the widget + 0xB0), with P2's gold in the number its
        // text prints (the print data *(widget +0x94) +0x84, read when drawn) and its "+gold" pop-ups off (+0x1B0[16]);
        // hud_layout moves that pass down under P1's (moneyP2Pass). No rolling count for P2: the number is his gold.
        constexpr uint32_t kMoneyTrans = 0x143998u;
        bool g_moneyPass2 = false;
        uint32_t g_moneyPasses = 0;
        float g_moneyWidth[2] = {0.0f, 0.0f}; // the counter's text width in each pass (log: the digits differ)

        // Both counters smaller, right-aligned where P1's ends, P2's under it with a gap: hud_layout reports P1's
        // counter's extent each frame (before this change) and scales every counter vertex about its top-right corner.
        constexpr float kMoneyScale = 0.7f, kMoneyGap = 6.0f;
        float g_moneyNow[4] = {1e9f, -1e9f, 1e9f, -1e9f}, g_moneyExt[4] = {0, 0, 0, 0}; // x0 x1 y0 y1
        bool g_moneySeen = false;

        void secondMoney(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_moneyPass2 || !g_p2 || !isGene(g_p2) || !g_p2DataReady || !coreData())
                return;
            if (g_moneyNow[0] < g_moneyNow[1])
            {
                std::memcpy(g_moneyExt, g_moneyNow, sizeof(g_moneyExt));
                g_moneySeen = true;
            }
            g_moneyNow[0] = g_moneyNow[2] = 1e9f;
            g_moneyNow[1] = g_moneyNow[3] = -1e9f;
            const uint32_t widget = GPR_U32(ctx, 18) - 0xB0u;
            const uint32_t print = rd32(widget + 0x94u);
            if (!print)
                return;
            int32_t gold;
            std::memcpy(&gold, g_live == 2 ? g_ram + ((coreData() + 0x20u) & PS2_RAM_MASK) : g_p2Data + 0x20u, 4);
            const uint32_t shown = rd32(print + 0x84u);
            uint8_t pops[16];
            std::memcpy(pops, g_ram + ((widget + 0x1B0u) & PS2_RAM_MASK), 16);
            std::memset(g_ram + ((widget + 0x1B0u) & PS2_RAM_MASK), 0, 16);
            wr32(print + 0x84u, static_cast<uint32_t>(std::max(0, gold)));
            g_moneyPass2 = true;
            callGuest(rdram, ctx, runtime, kMoneyTrans, {widget});
            g_moneyPass2 = false;
            ++g_moneyPasses;
            wr32(print + 0x84u, shown);
            std::memcpy(g_ram + ((widget + 0x1B0u) & PS2_RAM_MASK), pops, 16);
        }

        // Both bars side by side: hud_layout reports each frame's extent of P1's bar (as drawn by the game, before this
        // change) and scales every player-bar vertex about its bottom-left corner; P2's pass is moved right by one
        // scaled bar width and a gap. Last frame's extent is used, so nothing moves before one has been seen.
        constexpr float kBarScale = 0.62f, kBarGap = 6.0f;

        // MoveObj 0x30F15C: $a1 = the object about to move.
        int g_liveBefore = 1;  // whose data was live before a Gene's move
        bool g_p1Moving = false;
        void beforeMove(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = GPR_U32(ctx, 5);
            if (isGene(obj) && obj == player1() && g_testPlace.player) // test: place (the Gene's own setter, vtable +0x70)
            {
                const uint32_t gene = g_testPlace.player == 2 ? g_p2 : obj;
                const uint32_t pos = isGene(gene) ? callVirtual(rdram, ctx, runtime, gene, 0x68u, {}) : 0u;
                if (pos)
                {
                    const uint32_t sp = GPR_U32(ctx, 29), vec = (sp - 0x100u) & ~0xFu;
                    std::memcpy(g_ram + (vec & PS2_RAM_MASK), g_ram + (pos & PS2_RAM_MASK), 16);
                    std::memcpy(g_ram + (vec & PS2_RAM_MASK), &g_testPlace.x, 4);
                    std::memcpy(g_ram + ((vec + 8u) & PS2_RAM_MASK), &g_testPlace.z, 4);
                    SET_GPR_U32(ctx, 29, vec - 0x40u);
                    callVirtual(rdram, ctx, runtime, gene, 0x70u, {vec});
                    SET_GPR_U32(ctx, 29, sp);
                    if (g_testPlace.yaw < 1e8f)
                        std::memcpy(g_ram + ((gene + 0x104u) & PS2_RAM_MASK), &g_testPlace.yaw, 4);
                }
                g_testPlace.player = 0;
            }
            if (isGene(obj) && obj == player1() && (g_testCloseUp || g_testCloseUpFrames)) // test: closeup
            {
                if (g_testCloseUp)
                {
                    const uint32_t gene = g_testCloseUp == 2 ? g_p2 : obj;
                    if (isGene(gene))
                        callGuest(rdram, ctx, runtime, 0x124EC0u, {gene}); // the Gene's own close-up (a special's)
                    g_testCloseUp = 0;
                }
                else if (--g_testCloseUpFrames == 0)
                    callGuest(rdram, ctx, runtime, 0x138D40u, {kPlayerCam, 0u}); // cCamManager_setPlCamera
            }
            if (g_testDown && isGene(obj)) // test: the enemy's own move clears the bit each frame; set it for the chooser
                g_ram[(g_testDown + 0x3ACu) & PS2_RAM_MASK] |= 0x0Cu; // 4: stompable (the offer's query), 8: down (cEm00_ckDown)
            if (g_rouletteSwapped) // safety: a wheel pass that never reached its end hook
                rouletteEnd(rdram, ctx, runtime);
            actionRestore();
            if (!g_p2 || !isGene(g_p2))
                return;
            const uint32_t p1 = player1();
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
                g_liveBefore = setLive(2); // his techniques, combos, hp: Gene's move reads and writes them in the record
                swapPads();
                wr32(kPlayerObj, g_p2);
                g_swapped = true;
                return;
            }
            if (obj == p1)
            {
                g_liveBefore = setLive(1); // P1 moves with his own (a menu of P2's may be open)
                g_p1Moving = true;
                if (g_leads)
                    wr32(kPlayerObj, p1);
                return;
            }
            // Props (object ids 0x300..0x3FF: gold, items, scrolls, things to carry or break) do their own player checks
            // (pick up by walking in, offer an action button): the nearer Gene is "the player" for them, with his data.
            if (isGene(p1) && isProp(obj) && hp(g_p2) > 0 && rd32(kPlayerObj) != g_p2 &&
                (hp(p1) <= 0 || dist2(obj, g_p2) < dist2(obj, p1)))
            {
                g_p1 = rd32(kPlayerObj);
                wr32(kPlayerObj, g_p2);
                g_retargeted = true;
                g_propLive = setLive(2);
                g_propSwapped = true;
                static std::unordered_map<uint32_t, bool> seen; // log: each prop kind once
                uint16_t id;
                std::memcpy(&id, g_ram + ((obj + 0x2FEu) & PS2_RAM_MASK), 2);
                if (!seen[id])
                {
                    seen[id] = true;
                    KM_INFO(Game, "coop: prop kind 0x" << std::hex << id << " moves for player 2 (he is nearer)");
                }
                return;
            }
            if (!isGene(p1) || !isEnemy(obj))
                return;
            ++g_enemies;
            const uint32_t target = chooseTarget(obj, p1);
            if (target == g_p2)
                ++g_onP2;
            if (target == rd32(kPlayerObj))
                return;
            g_p1 = rd32(kPlayerObj); // put back after: P1, or P2 while he leads
            wr32(kPlayerObj, target);
            g_retargeted = true;
        }

        // Diagnostics: a Gene in the roulette (phase 0x2B), logged when its state changes.
        void logRoulette(uint32_t obj, int who)
        {
            static uint64_t was[3] = {};
            const uint8_t *g = g_ram + (obj & PS2_RAM_MASK);
            static int after[3] = {};
            if (g[0x2F5] == 0x2B)
                after[who] = 45; // and 1.5 s after it: what the pick started
            else if (after[who] > 0)
                --after[who];
            else
                return;
            const uint64_t now = uint64_t(g[0x2F4]) | uint64_t(g[0x2F5]) << 8 | uint64_t(g[0x2F6]) << 16 |
                                 uint64_t(rd32(obj + 0x15B8u) & 0xFF) << 24 | uint64_t(rd32(obj + 0x15F4u)) << 32;
            if (now == was[who])
                return;
            was[who] = now;
            KM_INFO(Game, "coop: p" << who << " roulette mode " << int(g[0x2F4]) << " phase 0x" << std::hex << int(g[0x2F5])
                                    << std::dec << " step " << int(g[0x2F6]) << " picked " << rd32(obj + 0x15B8u) << " timer "
                                    << rd32(obj + 0x15B0u) << " 15F4 0x" << std::hex << rd32(obj + 0x15F4u) << " 15BC "
                                    << rd32(obj + 0x15BCu) << " 165C 0x" << rd32(obj + 0x165Cu));
        }

        // MoveObj 0x30F170: $a0 = the object that just moved.
        void afterMove(uint8_t *, R5900Context *, PS2Runtime *)
        {
            if (g_retargeted)
            {
                wr32(kPlayerObj, g_p1);
                g_retargeted = false;
                if (g_propSwapped)
                {
                    setLive(g_propLive);
                    g_propSwapped = false;
                }
                return;
            }
            if (g_p1Moving)
            {
                logRoulette(rd32(kPlayerObj), 1);
                setLive(g_liveBefore);
                g_p1Moving = false;
                if (g_leads)
                    wr32(kPlayerObj, g_p2);
                return;
            }
            if (!g_swapped)
                return;
            logRoulette(g_p2, 2);
            {
                static bool stomping = false; // log: P2's stomp (mode 0 phase 0x11) as it starts
                const bool now = g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F4] == 0 && g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F5] == 0x11;
                if (now && !stomping)
                    KM_INFO(Game, "coop: player 2 stomps 0x" << std::hex << rd32(g_p2 + 0x640u) << " (player 1 phase 0x" // g_p1: P1 while P2 moves
                                                            << int(g_ram[(g_p1 & PS2_RAM_MASK) + 0x2F5]) << ")");
                stomping = now;
            }
            {
                const uint8_t *g = g_ram + (g_p2 & PS2_RAM_MASK);
                const bool roulette = g[0x2F4] == 0 && g[0x2F5] == 0x2B;
                if (roulette && !g_leads)
                {
                    g_leads = true;
                    g_leadP1 = g_p1;
                    g_leadMoves = 0;
                    g_leadPhase = 0;
                    KM_INFO(Game, "coop: player 2 leads (his roulette)");
                }
                else if (g_leads && !roulette && g_leadPhase == 0 && g[0x2F4] == 0)
                    g_leadPhase = g[0x2F5]; // the pick's move (or back to idle: then it ends next move)
                else if (g_leads && ((!roulette && g[0x2F5] != g_leadPhase) || g[0x2F4] != 0 || ++g_leadMoves > 900u || hp(g_p2) <= 0))
                {
                    g_leads = false;
                    KM_INFO(Game, "coop: player 1 leads again");
                }
            }
            swapPads();
            wr32(kPlayerObj, g_leads ? g_p2 : g_p1);
            g_swapped = false;
            setLive(g_liveBefore);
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
                                            << " | enemies " << g_enemies << " on p2 " << g_onP2 << " | cam " << kCamModeNames[g_camMode] << " zoom " << g_zoom << " pitch+ " << g_pitchOut
                                            << " side " << g_sideYaw
                                            << " view " << std::atan2(rdf(0x463050u + 0x200u) - rdf(0x463050u + 0x210u),
                                                                       rdf(0x463050u + 0x208u) - rdf(0x463050u + 0x218u))
                                            << " line " << std::atan2(g_lineX, g_lineZ) << " | save hp " << (coreData() ? int(rd32(coreData() + 0x84u)) : -1)
                                            << " gold live " << (coreData() ? int(rd32(coreData() + 0x20u)) : -1) << " other "
                                            << [] { int32_t g; std::memcpy(&g, g_p2Data + 0x20u, 4); return g; }() << " live p" << g_live << " orbs rec " << orbs(coreData() ? rd32(kCoreSave) + 0xA8u : 0u, nullptr)
                                            << " other " << orbs(0u, g_p2Data + 0xA8u)
                                            << " p2 bars " << g_bars << " shown p1 " << g_p1Shown << " p2 " << g_p2Shown << " money passes " << g_moneyPasses << " width p1 " << g_moneyWidth[0] << " p2 " << g_moneyWidth[1]
                                            << " lv pts " << rd16s(coreData() + 0x1Cu) << " bar lv p1 " << g_p1Lv << " p2 " << g_p2Lv
                                            << " bar ext " << g_ext[0] << ".." << g_ext[1] << " x " << g_ext[2] << ".." << g_ext[3]);
            }
            g_enemies = g_onP2 = 0; // P2 moves once a frame: the counts are per frame
        }
    }

    float cameraZoom() { return g_zoomOut.load(std::memory_order_relaxed); }

    float cameraPitchAdd() { return g_p2 ? g_pitchOut : 0.0f; }

    bool hudP2Pass() { return g_barPass2; }
    bool moneyP2Pass() { return g_moneyPass2; }

    bool moneyLayout(float &ax, float &ay, float &scale, float &dy)
    {
        if (!g_moneySeen || !g_p2 || !isGene(g_p2))
            return false;
        ax = g_moneyExt[1];
        ay = g_moneyExt[2];
        scale = kMoneyScale;
        dy = g_moneyPass2 ? (g_moneyExt[3] - g_moneyExt[2]) * kMoneyScale + kMoneyGap : 0.0f;
        return true;
    }

    void noteMoneyExtent(float x0, float x1, float y0, float y1)
    {
        if (g_moneyPass2)
            return;
        g_moneyNow[0] = std::min(g_moneyNow[0], x0);
        g_moneyNow[1] = std::max(g_moneyNow[1], x1);
        g_moneyNow[2] = std::min(g_moneyNow[2], y0);
        g_moneyNow[3] = std::max(g_moneyNow[3], y1);
    }
    void noteMoneyWidth(float width) { g_moneyWidth[g_moneyPass2 ? 1 : 0] = width; }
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
        static const bool menu = [] { const char *v = std::getenv("KAMITE_COOP_TEST_P2"); return v && std::string(v) == "menu"; }();
        static std::atomic<uint32_t> polls{0};
        static const bool cam = [] { const char *v = std::getenv("KAMITE_COOP_TEST_P2"); return v && std::string(v) == "cam"; }();
        if (cam) // Select every 20 s: the next camera mode
        {
            const uint32_t m = polls.fetch_add(1u) % 1200u;
            state = {};
            state.connected = true;
            if (m < 6u)
                state.buttons = 0x0001u; // Select
            return;
        }
        static const std::string mode = [] { const char *v = std::getenv("KAMITE_COOP_TEST_P2"); return std::string(v ? v : ""); }();
        if (mode == "stomp") // walk + Square for 1.5 s, then Circle every few polls for 0.5 s (the stomp button)
        {
            const uint32_t m = polls.fetch_add(1u) % 120u;
            state = {};
            state.connected = true;
            if (m < 40u)
                state.leftY = 0x00u;
            if (m >= 40u && m < 90u && (m % 10u) < 4u)
            {
                state.buttons = 0x8000u;
                state.pressure[static_cast<size_t>(ps2x::iop::PadPressure::Square)] = 0xFFu;
            }
            if (m >= 90u && (m % 6u) < 3u)
                state.buttons = 0x2000u; // Circle (command bit 35: the stomp button, A on a Switch pad)
            return;
        }
        if (mode == "far") // the stick up, left, down, right for 10 s each (away from P1 and back), Square now and then
        {
            const uint32_t m = polls.fetch_add(1u) % 2400u;
            state = {};
            state.connected = true;
            if (m < 600u)
                state.leftY = 0x00u;
            else if (m < 1200u)
                state.leftX = 0x00u;
            else if (m < 1800u)
                state.leftY = 0xFFu;
            else
                state.leftX = 0xFFu;
            if (m % 200u < 4u)
            {
                state.buttons = 0x8000u;
                state.pressure[static_cast<size_t>(ps2x::iop::PadPressure::Square)] = 0xFFu;
            }
            return;
        }
        if (mode == "toggle" || mode == "roulette")
        {
            // toggle: L3+R3 every 20 s. roulette: R1 every 20 s (opens the wheel), Cross 1 s later (picks).
            const uint32_t m = polls.fetch_add(1u) % 1200u;
            state = {};
            state.connected = true;
            if (m < 6u)
                state.buttons = mode == "toggle" ? 0x0006u : 0x0800u; // L3+R3 / R1
            else if (mode == "roulette" && m >= 60u && m < 66u)
                state.buttons = 0x4000u; // Cross (the roulette's OK with western buttons)
            return;
        }
        if (menu) // Start every 10 s: opens the pause menu, the next one closes it
        {
            const uint32_t m = polls.fetch_add(1u) % 600u;
            state = {};
            state.connected = true;
            if (m < 6u)
                state.buttons = 0x0008u; // Start (active high, wire = ~buttons)
            return;
        }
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


    // Is obj still in the game's object list (D_00754C30: -> PtrVec {+4 begin, +8 end})? A room change tears the
    // objects down: player 2 goes with them and is made again at the next stage start (spawnP2).
    namespace
    {
        bool inObjectList(uint32_t obj)
        {
            const uint32_t vec = rd32(0x754C30u);
            if (!vec)
                return false;
            const uint32_t begin = rd32(vec + 4u), end = rd32(vec + 8u);
            if (end < begin || end - begin > 0x4000u)
                return false;
            for (uint32_t it = begin; it < end; it += 4u)
                if (rd32(it) == obj)
                    return true;
            return false;
        }

        // KAMITE_COOP_TEST_JUMP=frame:room:index,... (game frames since boot; online the game's frame count; room in hex): forced room jumps through
        // debug_tools (the game's own door jump), for headless tests of room changes and cutscenes. A jump the game
        // refuses (Gene not in play) is tried again each frame.
        struct TestJump
        {
            uint32_t frame;
            uint16_t room;
            uint8_t index;
        };
        std::vector<TestJump> g_jumps;
        uint32_t g_frame = 0;
    }

    namespace
    {
        // L3+R3 on controller 2 (or KAMITE_COOP_TEST_TOGGLE=frame,frame,...): player 2 leaves or comes back mid-game.
        // Leaving: his data (techniques, money, vital...) to coop_p2.dat and his Gene released the way the game
        // releases objects (ReleaseObj: the class's release, then flagged; MoveObj skips it, the list drops it).
        // Coming back: made as at a room's setup, beside player 1, with his saved vital.
        constexpr uint32_t kReleaseObj = 0x312708u, kBtnL3 = 0x200u, kBtnR3 = 0x400u;
        bool g_comboHeld = false;
        std::vector<uint32_t> g_testToggles;

        void toggleP2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (screenOpen() || g_swapped || g_retargeted || g_rouletteSwapped || g_leads)
                return;
            if (g_p2)
            {
                g_wantP2 = false;
                giveMenu(false);
                g_rouletteP2 = false;
                setLive(1);
                saveP2Data();
                const uint32_t player = rd32(kPlayerObj), flags = rd32(kPlayerFlags);
                callGuest(rdram, ctx, runtime, kReleaseObj, {g_p2});
                wr32(kPlayerObj, player); // Gene's release may forget "the player" and its ready flag: P1 stays
                wr32(kPlayerFlags, flags);
                g_p2 = 0;
                g_p2BarOf = 0;
                g_target.clear();
                int32_t gold;
                std::memcpy(&gold, g_p2Data + 0x20u, 4);
                KM_INFO(Game, "coop: player 2 left (data " << (netplay::localPlayer() == 2 ? "kept by the host" : "saved") << ", gold " << gold << ")");
                return;
            }
            g_wantP2 = true;
            spawnP2(rdram, ctx, runtime);
            if (!g_p2)
                KM_WARN(Game, "coop: player 2 could not come back here");
        }
    }

    void onFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_frame; // the test jumps below work with co-op off too (control runs)
        if (g_on && g_p2)
        {
            static bool p1Stomping = false; // log: player 1's stomp as it starts, with player 2's phase
            const uint32_t p1 = player1();
            const bool now = isGene(p1) && g_ram[(p1 & PS2_RAM_MASK) + 0x2F4] == 0 && g_ram[(p1 & PS2_RAM_MASK) + 0x2F5] == 0x11;
            if (now && !p1Stomping)
                KM_INFO(Game, "coop: player 1 stomps 0x" << std::hex << rd32(p1 + 0x640u) << " (player 2 phase 0x"
                                                        << int(g_ram[(g_p2 & PS2_RAM_MASK) + 0x2F5]) << ")");
            p1Stomping = now;
        }
        if (g_on && g_p2 && !inObjectList(g_p2))
        {
            KM_INFO(Game, "coop: player 2 left with the room (frame " << g_frame << ")");
            if (g_leads && rd32(kPlayerObj) == g_p2)
                wr32(kPlayerObj, g_leadP1);
            g_leads = false;
            g_p2 = 0;
            g_p2BarOf = 0;
            g_target.clear();
        }
        if (g_on && g_p2)
            shareSkills();
        if (g_on)
        {
            const uint32_t held2 = rd32(work::kAddress + kPadBlock); // the pad-2 block's held bits
            const bool combo = (held2 & (kBtnL3 | kBtnR3)) == (kBtnL3 | kBtnR3);
            static uint32_t clicksWere = 0;
            if (const uint32_t clicks = held2 & (kBtnL3 | kBtnR3); clicks != clicksWere) // live check of the combo
            {
                KM_INFO(Game, "coop: pad 2 stick clicks " << ((clicks & kBtnL3) ? "L3 " : "") << ((clicks & kBtnR3) ? "R3" : "")
                                                         << (clicks ? "" : "released"));
                clicksWere = clicks;
            }
            bool test = false;
            for (uint32_t f : g_testToggles)
                test |= f == g_frame;
            if ((combo && !g_comboHeld) || test)
                toggleP2(rdram, ctx, runtime);
            g_comboHeld = combo;
        }
        if (g_frame == 1u)
        {
            if (const char *v = std::getenv("KAMITE_COOP_TEST_TOGGLE"); v && *v)
                for (std::istringstream in(v); in.good();)
                {
                    uint32_t f = 0;
                    if (in >> f)
                        g_testToggles.push_back(f);
                    in.ignore(1);
                }
            if (const char *v = std::getenv("KAMITE_COOP_TEST_JUMP"); v && *v)
            {
                std::string s(v);
                for (size_t at = 0; at < s.size();)
                {
                    const size_t end = std::min(s.find(',', at), s.size());
                    unsigned f = 0, r = 0, i = 0;
                    if (std::sscanf(s.substr(at, end - at).c_str(), "%u:%x:%u", &f, &r, &i) == 3)
                        g_jumps.push_back({f, static_cast<uint16_t>(r), static_cast<uint8_t>(i)});
                    at = end + 1;
                }
                std::ostringstream list;
                for (const auto &p : debug_tools::jumpPoints())
                    list << " r" << std::hex << p.room << ":" << std::dec << int(p.index);
                KM_INFO(Game, "coop: test jumps " << g_jumps.size() << "; jump points:" << list.str());
            }
        }
        // KAMITE_COOP_TEST_GOLD=frame:amount: the game's cCoreSave_addGold at that frame (as a pickup calls it).
        static uint32_t goldFrame = 0, goldAmount = 0;
        if (g_frame == 1u)
            if (const char *v = std::getenv("KAMITE_COOP_TEST_GOLD"); v && *v)
                std::sscanf(v, "%u:%u", &goldFrame, &goldAmount);
        if (goldFrame && g_frame == goldFrame && g_on && g_p2DataReady)
        {
            callGuest(rdram, ctx, runtime, 0x1FA750u, {kCoreSave, goldAmount});
            int32_t other;
            std::memcpy(&other, g_p2Data + 0x20u, 4);
            KM_INFO(Game, "coop: test gold +" << goldAmount << ": record " << int32_t(rd32(coreData() + 0x20u))
                                               << ", other wallet " << other << ", live p" << g_live);
        }
        // KAMITE_COOP_TEST_STOMP=frame: the stomp callback fired for P2 on the nearest enemy (as stompP2 does), phase logged.
        static uint32_t stompFrame = 0;
        if (g_frame == 1u)
            if (const char *v = std::getenv("KAMITE_COOP_TEST_STOMP"); v && *v)
                stompFrame = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
        if (stompFrame && g_frame >= stompFrame && g_on && g_p2 && isGene(g_p2) && !g_target.empty())
        {
            uint32_t best = 0;
            for (const auto &e : g_target)
                if (inObjectList(e.first) && isEnemy(e.first) && (!best || dist2(g_p2, e.first) < dist2(g_p2, best)))
                    best = e.first;
            if (best)
            {
                const uint32_t player = rd32(kPlayerObj);
                wr32(kPlayerObj, g_p2);
                callGuest(rdram, ctx, runtime, kStompCallback, {best});
                wr32(kPlayerObj, player);
                const uint8_t *g = g_ram + (g_p2 & PS2_RAM_MASK);
                KM_INFO(Game, "coop: test stomp: p2 mode " << int(g[0x2F4]) << " phase 0x" << std::hex << int(g[0x2F5]) << " target 0x"
                                                           << rd32(g_p2 + 0x640u) << " (enemy 0x" << best << ")");
                stompFrame = 0;
            }
        }
        // KAMITE_COOP_TEST_LEVEL=frame:points: the level gauge's points (save +0x1C, shared) set at that frame.
        static uint32_t levelFrame = 0;
        static int levelPoints = 0;
        if (g_frame == 1u)
            if (const char *v = std::getenv("KAMITE_COOP_TEST_LEVEL"); v && *v)
                std::sscanf(v, "%u:%d", &levelFrame, &levelPoints);
        if (levelFrame && g_frame == levelFrame && coreData())
        {
            const int16_t pts = static_cast<int16_t>(levelPoints);
            std::memcpy(g_ram + ((coreData() + 0x1Cu) & PS2_RAM_MASK), &pts, 2);
            KM_INFO(Game, "coop: test level points " << pts);
        }
        // Online the game's own frame count (in the state, the same on both machines at the same lockstep frame): the
        // jump comes on the same frame on both. Offline the frames since boot.
        const uint32_t jumpFrame = netplay::localPlayer() ? rd32(work::kAddress + work::kFrameCount) : g_frame;
        if (!g_jumps.empty() && jumpFrame >= g_jumps.front().frame)
        {
            const TestJump j = g_jumps.front();
            if (debug_tools::jumpTo(rdram, ctx, runtime, j.room, j.index))
            {
                KM_INFO(Game, "coop: test jump to r" << std::hex << j.room << ":" << std::dec << int(j.index) << " at frame " << jumpFrame);
                g_jumps.erase(g_jumps.begin());
            }
        }
    }

    uint32_t player2Object() { return g_p2; }
    void testHoldDown(uint32_t enemy) { g_testDown = enemy; }
    void testEnemiesOnP2(bool on) { g_testOnP2 = on; }
    void testPlace(int player, float x, float z, float yaw) { g_testPlace = {player, x, z, yaw}; }
    void testCloseUp(int player, uint32_t frames)
    {
        g_testCloseUp = player;
        g_testCloseUpFrames = frames ? frames : 1u;
    }
    uint32_t player1Object() { return player1(); }

    namespace
    {
        // Co-op's own state between frames, in save states ("kamite.coop"): a state loaded on another machine (netplay)
        // or later goes on with the same player 2, his data and the camera mode. Not kept: the per-frame swaps (never
        // open between frames), the HUD's measurements, the log counters.
        template <class Ar>
        void coopState(Ar &ar)
        {
            uint32_t version = 4u;
            ar.raw(&version, 4);
            if (version < 1u || version > 4u)
                throw ps2x::state::Error("kamite.coop: unknown version");
            const auto pod = [&ar](auto &v) { ar.raw(&v, sizeof(v)); };
            pod(g_wantP2), pod(g_p2Rec), pod(g_p2), pod(g_p2BarOf), pod(g_p2Bar), pod(g_leads), pod(g_leadP1);
            pod(g_leadMoves), pod(g_leadPhase), pod(g_moves), pod(g_zoom), pod(g_camMode), pod(g_lineX), pod(g_lineZ);
            pod(g_sideYaw), pod(g_sideInit), pod(g_eyeSaved), pod(g_eyeTurned), pod(g_pitchOut), pod(g_p2Data);
            pod(g_p2DataReady), pod(g_live), pod(g_menuP2), pod(g_wantMenu), pod(g_frame), pod(g_comboHeld);
            pod(g_p1Moving), pod(g_liveBefore);
            if (version >= 2u)
                pod(g_p2Heat), pod(g_unitOwners);
            if (version >= 3u)
            {
                std::vector<uint8_t> file;
                if constexpr (!Ar::kLoading)
                    if (!g_p2DataReady) // P2's data not made yet: the file it will come from
                    {
                        std::ifstream in(p2DataPath(), std::ios::binary);
                        file.assign(std::istreambuf_iterator<char>(in), {});
                    }
                ps2x::state::fields(ar, file);
                g_hostP2File = std::move(file), g_hostP2FileSet = true;
            }
            if (version >= 4u)
                pod(g_p2Act), pod(g_p2Game);
            std::vector<uint32_t> targets;
            for (const auto &e : g_target)
                targets.insert(targets.end(), {e.first, e.second});
            ps2x::state::fields(ar, targets);
            if constexpr (Ar::kLoading)
            {
                g_target.clear();
                for (size_t i = 0; i + 1u < targets.size(); i += 2u)
                    g_target[targets[i]] = targets[i + 1u];
                g_zoomOut.store(g_zoom, std::memory_order_relaxed);
            }
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_ram = runtime.memory().getRDRAM();
        ps2x::savestate::registerExtension(
            "kamite.coop", [](ps2x::state::Writer &out) { coopState(out); }, [](ps2x::state::Reader &in) { coopState(in); });
        ps2xRegisterHostHook("km_coop_spawn", &spawnP2);
        ps2xRegisterHostHook("km_coop_before_move", &beforeMove);
        ps2xRegisterHostHook("km_coop_after_move", &afterMove);
        ps2xRegisterHostHook("km_coop_pad_rec", &padRecP2);
        ps2xRegisterHostHook("km_coop_camera_begin", &cameraBegin);
        ps2xRegisterHostHook("km_coop_camera_end", &cameraEnd);
        ps2xRegisterHostHook("km_coop_draw_begin", &drawBegin);
        ps2xRegisterHostHook("km_coop_draw_end", &drawEnd);
        ps2xRegisterHostHook("km_coop_parts_s1", &partsS1);
        ps2xRegisterHostHook("km_coop_parts_s4", &partsS4);
        ps2xRegisterHostHook("km_coop_plbar", &secondBar);
        ps2xRegisterHostHook("km_coop_add_gold", &addGoldBoth);
        ps2xRegisterHostHook("km_coop_money", &secondMoney);
        ps2xRegisterHostHook("km_coop_roulette_list", &rouletteList);
        ps2xRegisterHostHook("km_coop_roulette_begin", &rouletteBegin);
        ps2xRegisterHostHook("km_coop_roulette_end", &rouletteEnd);
        ps2xRegisterHostHook("km_coop_action_begin", &actionBegin);
        ps2xRegisterHostHook("km_coop_action_end", &actionEnd);
        ps2xRegisterHostHook("km_coop_action_set", &actionSet);
        ps2xRegisterHostHook("km_coop_action_unit", &actionUnit);
        ps2xRegisterHostHook("km_coop_room_move_done", &roomMoveDone);
        ps2xRegisterHostHook("km_coop_action_done", &actionDone);
        ps2xRegisterHostHook("km_coop_heat_add", &heatAdd);
        const char *v = std::getenv("KAMITE_COOP");
        const bool on = g_ram && v && *v && *v != '0';
        g_on = on;
        ps2xSetPatchFlag("coop", on);
        if (on)
        {
            KM_INFO(Game, "coop: on (player 2 = controller 2)");
            // Quick states and the mouse act on one player's machine only (the owner's two-PC test): off in co-op.
            ps2x::savestate::setQuickBlocked(true);
            ps2_host_input::setMouseOff(true);
        }
    }
}
