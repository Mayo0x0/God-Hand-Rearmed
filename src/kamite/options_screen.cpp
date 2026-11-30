// The OPTIONS screen of God Hand: Rearmed. See options_screen.h; the plan and the game's side: claude/rearmed-options.md.
//
// The game's two Options screens are cIDBase layouts with a sub-screen object around them (vtables 0x41FB20 pause,
// 0x41FBE8 title; 8-byte entries {delta, pfn}): entry 2 opens (loads id/local/us/idsubscroption[t]_us.idd: the file
// at +0x50, mode +0x5A = 0, result +0x60 = 4 / 5, the layout's entries by id at +0x80 + 4 x id, the cursor row at
// +0x130 / +0x110), and every frame the sub-screen manager (0x160474) calls entry 5 (move: the pad) then entry 4
// (update: shows / hides entries, cIDBase_move) and reads +0x60: 0xA = back to the menu before, -1 = close the pause
// (Start), 0xB = reset the game, 0xD = load a game; anything else = stay. Entry 6 draws (cIDBase_trans). Modes: 0 the
// rows, 1 / 2 / 3 the controller page opening / up / closing (its own layout at +0xE0 / +0xC0), 4 (pause) the
// reset Yes / No (+0x131: 0 Yes, 1 No; the help entries show message 0x2008).
//
// We replace entries 2 (wrapped: our state starts), 3 (wrapped: our text goes), 4, 5 and 6 of both. In mode 0 they
// are ours: the pad (the menus' command word at 0x7474A0: +0x1A0 pressed, +0x1B0 repeating; bit 28 OK, 29 Cancel, 21
// Start, then up / down / left / right (menuKey.h); menu_buttons sets which buttons OK and Cancel
// are), the game's menu sounds (0x15E OK, 0x15F move, 0x161 back) and every entry hidden but the backdrop. The game
// draws only the backdrop (K's wall); the title, the text, the cursor and the Yes / No are the renderer's overlay
// (options_overlay.cpp, pcsx2gs_set_screen), sent every frame (faded with the game's screen fade) and cleared when
// the screen closes.
//
// Aspect ratio: while our list is up the screen is the port's own (hud::claimOwnScreen): nothing is narrowed or
// pillarboxed. The backdrop quad is stretched over the whole picture (the wall image is made for the aspect ratio);
// the overlay places its text in a text area as wide as the picture (at most 21:9, centred).
//
// The wall: the backdrop is texture 1 of the layout (a 512x512 PSMT8 picture uploaded as CT32 64x1024 from the file in
// RAM every frame; rows 0..447 the screen, 448..511 a strip of sprites: the bold row names, the cursor). A thread made
// at start reads the disc's file, maps the wall (cropped to the aspect ratio) onto the texture's own palette for
// rows 0..447, keeps the strip, and writes the result into the file in RAM while the screen is up; for that texture's
// name it writes the full image (the wall at 6x, the strip from the texture pack's image of the original texture when
// there is one, else the disc's scaled up) into cache/hd-options (kept between runs) and hands it to the GS.
#include "kamite/options_screen.h"
#include "kamite/paths.h"

#include "kamite/bone_tweaks.h"
#include "kamite/buck_breaker.h"
#include "kamite/button_prompts.h"
#include "kamite/camera.h"
#include "kamite/disc_files.h"
#include "kamite/frame_patches.h"
#include "kamite/function_hooks.h"
#include "kamite/game_layout.h"
#include "kamite/hd_textures.h"
#include "runtime/ps2_hotkeys.h"
#include "kamite/game_options.h"
#include "kamite/hud_layout.h"
#include "kamite/ini_file.h"
#include "kamite/log.h"
#include "kamite/keys_page.h"
#include "kamite/mapping_page.h"
#include "kamite/mash_assist.h"
#include "kamite/menu_buttons.h"
#include "kamite/menu_mouse.h"
#include "kamite/modern_controls.h"
#include "kamite/npc_poses.h"
#include "kamite/options_overlay.h"
#include "kamite/test_mode.h"
#include "kamite/options_pages.h"
#include "kamite/presets.h"
#include "kamite/prompt_art.h"
#include "kamite/prompt_hd.h"
#include "kamite/settings_table.h"
#include "kamite/sprint_traversal.h"
#include "kamite/style_presets.h"
#include "runtime/ps2_display_options.h"
#include "kamite/widescreen.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/iop_pad.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/ps2_audio.h"
#include "runtime/ps2_game_menu.h"
#include "runtime/ps2_input_options.h"

// raylib's image functions (CPU only): the wall's JPEG, cropping and resampling. Its ::Image is not hd_textures::Image.
#include "raylib.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

void ps2xSetVsyncLockWanted(bool on) noexcept; // runtime Kernel/EeScheduler.cpp: VSync OFF unlocks the vblank

namespace kamite::options_screen
{
    namespace
    {
        namespace fs = std::filesystem;

        // ---- the game ------------------------------------------------------------------------------------------
        // classFADE D_00747470, the screen fade the sub-screen manager runs between screens (col +0x10 -> col2 +0x14
        // over time +0x18 frames, count +0x1A, state +0x1C: bit 0 = drawn; to black holds, from black stops). Its
        // sprite is black at alpha 0x80 and above (the GS clamps).
        constexpr uint32_t kFade = 0x00747470u;
        constexpr uint32_t kIdTrans = 0x2AAC28u;   // cIDBase_trans(layout)
        constexpr uint32_t kIdMove = 0x2AAA40u;    // cIDBase_move(layout)
        constexpr uint32_t kSePlay = 0x2CB8A0u;    // (0x5FEE00, 0, id, -1, -1, 0, 0): the menus' sound calls
        constexpr uint32_t kSeManager = 0x5FEE00u;
        constexpr uint16_t kSeOk = 0x15Eu, kSeMove = 0x15Fu, kSeBack = 0x161u, kSeTick = 0x164u;
        constexpr uint32_t kCommand = game::GameWork::address(game::GameWork::kTrg);
        constexpr uint32_t kCommandRepeat = game::GameWork::address(game::GameWork::kRep);
        constexpr uint64_t kOk = 1ull << 28, kCancel = 1ull << 29, kStart = 1ull << 21;
        // The decomp's menuKey.h: one bit for the pad, one for the stick (left is bit 27, right 26).
        constexpr uint64_t kUp = 0x0001000001000000ull, kDown = 0x0002000002000000ull;
        constexpr uint64_t kLeft = 0x0004000008000000ull, kRight = 0x0008000004000000ull;
        constexpr uint32_t kNoDraw = game::kIdentFlagNoDraw;
        constexpr int32_t kResultBack = 0xA, kResultClose = -1, kResultReset = 0xB, kResultLoad = 0xD;

        // Sub-screen object fields (both screens).
        constexpr uint32_t kFile = 0x50u, kMode = 0x5Au, kResult = 0x60u, kIds = 0x80u;
        constexpr uint32_t kLayoutEnt = game::IDBase::kEnt, kLayoutEntNum = game::IDBase::kEntNum;
        namespace ent = game::IDBaseEnt;
        constexpr uint32_t kEntPosX = 0x38u, kEntPosY = 0x3Cu, kEntColour = 0x64u;

        enum class Action : uint8_t
        {
            Presets, // K, Nov 16: the carousel (claude/presets-design.md)
            Controls,
            Display,
            Graphics,
            Interface,
            Gameplay,
            Sound,
            LoadGame,
            ResetGame,
            Restore,
            Exit,
        };

        using Text = options_overlay::Row;

        // Help lines (K's, Nov 13; SOUND and the game's own rows: drafts / the game's wording).
        constexpr Text kPresetsText{"PRESETS", "Pre-configured settings templates for lazy\npeople who don't want to mess around."}; // K's, Nov 30
        constexpr Text kControlsText{"CONTROLS", "Camera & input settings."};
        // DISPLAY's draft and GRAPHICS taking K's old DISPLAY line (Nov 15: the picture moved to GRAPHICS).
        constexpr Text kDisplayText{"DISPLAY", "Window & screen settings."};
        constexpr Text kGraphicsText{"GRAPHICS", "Rendering & graphics settings."};
        constexpr Text kInterfaceText{"INTERFACE", "HUD options & button prompts."};
        constexpr Text kGameplayText{"GAMEPLAY", "Framerate & optional gameplay enhancements."};
        constexpr Text kSoundText{"SOUND", "Sound mode & volume levels."};
        constexpr Text kLoadText{"LOAD GAME", "Select a save file and\nrestart the game."};
        constexpr Text kResetText{"RESET GAME", "Return to title screen"};
        constexpr Text kRestoreText{"RESTORE DEFAULTS", "Set every option back to\nits default."};
        constexpr Text kExitText{"EXIT GAME", "Quit game"}; // quits the game (K, Nov 26), here and in the pause menu;
                                                             // "EXIT GAME" (K, Nov 29: clearer)
        constexpr const char *kQuitQuestion = "Really? Quit the game?\nWhat are you, chicken?"; // K's; a second confirm quits
        constexpr const char *kResetQuestion = "Would you really like to reset?"; // the game's own (message 0x2008)
        constexpr const char *kRestoreQuestion = "Set every option back to its default?";

        constexpr std::array<Text, 11> kPauseText{kPresetsText,   kControlsText, kDisplayText, kGraphicsText,
                                                  kInterfaceText, kGameplayText, kSoundText,   kLoadText,
                                                  kResetText,     kRestoreText,  kExitText};
        constexpr std::array<Action, 11> kPauseActions{Action::Presets,  Action::Controls,  Action::Display, Action::Graphics,
                                                       Action::Interface, Action::Gameplay, Action::Sound,   Action::LoadGame,
                                                       Action::ResetGame, Action::Restore,  Action::Exit};
        constexpr std::array<Text, 9> kTitleText{kPresetsText,  kControlsText, kDisplayText, kGraphicsText, kInterfaceText,
                                                 kGameplayText, kSoundText,    kRestoreText, kExitText};
        constexpr std::array<Action, 9> kTitleActions{Action::Presets,  Action::Controls, Action::Display,
                                                      Action::Graphics, Action::Interface, Action::Gameplay,
                                                      Action::Sound,    Action::Restore,  Action::Exit};

        struct Kind
        {
            const char *name;
            const char *file; // the layout on the disc
            uint32_t open, close, update, move, draw; // vtable entries 2, 3, 4, 5, 6
            uint32_t page;                            // the controller page's layout
            int ids;                                  // entries by id at +0x80
            int hideUpTo;                             // ids 0..hideUpTo: rows, values and the cursor
            const Text *text;
            const Action *actions;
            int rowCount;
        };
        const Kind kKinds[2] = {
            {"pause", "idsubscroption_us.idd", 0x166638u, 0x166730u, 0x166780u, 0x166BB8u, 0x166B60u, 0xE0u, 24, 15,
             kPauseText.data(), kPauseActions.data(), static_cast<int>(kPauseText.size())},
            {"title", "idsubscroptiont_us.idd", 0x1673D0u, 0x1674C8u, 0x167518u, 0x167908u, 0x1678B8u, 0xC0u, 16, 13,
             kTitleText.data(), kTitleActions.data(), static_cast<int>(kTitleText.size())},
        };
        enum
        {
            kPause = 0,
            kTitle = 1,
        };

        // ---- guest memory --------------------------------------------------------------------------------------
        uint8_t *g_ram = nullptr;
        uint8_t *at(uint32_t address) { return g_ram + (address & PS2_RAM_MASK); }
        uint32_t rd32(uint32_t address)
        {
            uint32_t v;
            std::memcpy(&v, at(address), sizeof(v));
            return v;
        }
        uint64_t rd64(uint32_t address)
        {
            uint64_t v;
            std::memcpy(&v, at(address), sizeof(v));
            return v;
        }
        float rdF(uint32_t address)
        {
            float v;
            std::memcpy(&v, at(address), sizeof(v));
            return v;
        }
        void wr32(uint32_t address, uint32_t v) { std::memcpy(at(address), &v, sizeof(v)); }
        void wrF(uint32_t address, float v) { std::memcpy(at(address), &v, sizeof(v)); }
        bool valid(uint32_t address, uint32_t bytes = 4u) { return address >= 0x100000u && address + bytes <= PS2_RDRAM_SIZE; }

        // A guest function run to its end on a copy of the registers (game_options' callGuest).
        bool callGuest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, std::initializer_list<uint32_t> args,
                       uint32_t *result = nullptr)
        {
            if (!runtime || !runtime->hasFunction(address))
                return false;
            PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(address);
            if (!fn)
                return false;
            const R5900Context saved = *ctx;
            int reg = 4;
            for (uint32_t a : args)
            {
                if (reg > 11)
                    break;
                SET_GPR_U32(ctx, reg, a);
                ++reg;
            }
            ctx->pc = address;
            runtime->eeScheduler().beginHostCall();
            fn(rdram, ctx, runtime);
            runtime->eeScheduler().endHostCall();
            if (result)
                *result = GPR_U32(ctx, 2);
            *ctx = saved;
            return true;
        }

        void sound(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint16_t id)
        {
            callGuest(rdram, ctx, runtime, kSePlay, {kSeManager, 0u, id, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u});
        }

        // A case being recorded or replayed: both EXITs as the game had them (back / close), so the cases recorded
        // before Quit game replay as they were and new ones replay as recorded.
        bool caseRun()
        {
            return test_mode::recording() || test_mode::replayFrame() != test_mode::kReplayIdle;
        }

        // EXIT's second confirm (K, Nov 26): the game ends as when its window is closed.
        void quitGame(PS2Runtime *runtime)
        {
            KM_INFO(Game, "options screen: Quit game");
            if (runtime)
                runtime->requestStop();
        }

        // The volume sliders' previews (K, Nov 16): each step plays a sound of that kind at the new volume, cutting the
        // last one off. Sound Effects: the spank's slap (core 0xF6: Gene's Spanking motion, em00 motion 1339's SEQ at
        // frame 5), the menus' call. Voices: one of Gene's item pickup lines. The game's own pickup sound (0xF8 -> pl00
        // record 48, type 0x31) only plays with Gene as its owner in play: without one (the title screen) it hissed
        // (K, Nov 16). So, as Signal Style Switch does, record 48 is pointed at one line (type 0x30, +0x28 = the afd
        // entry: plays without an owner, like the title's narration) and put back 2 s later. pl00.afs lines 0..13 are the
        // positive ones in pairs (Wow, Real!, Nice, I love it, Awesome, Cool, Well how?, Great); 14 is "Shit!".
        constexpr uint16_t kSeSpank = 0xF6u, kSePickupLine = 0xF8u;
        constexpr uint32_t kSeCallObj = 0x2CBA48u, kSeStop = 0x2CBBA0u; // cSnd_SeCall(snd, bank, id, obj, 0..), cSnd_SeStop
        constexpr uint32_t kPlayer = game::GameWork::address(game::GameWork::kPlayerObj); // Gene (0 on the title screen)
        constexpr uint32_t kSdeBanks = 0x76DF10u, kGeneBank = 3u, kPickupRecord = 48u; // style_presets.cpp has the layout
        constexpr uint16_t kPickupOwnLine = 14u, kPositiveLines = 14u;
        constexpr int64_t kRecordBackMs = 2000;
        int64_t nowMsSteady()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        uint32_t g_previewHandle = 0u;
        // The Voices slider's line: due this long after its last step (the menu's key repeat steps it every ~0.1 s
        // while held, so it plays once the slider is let go). 0 = none waiting.
        constexpr int64_t kVoiceSettleMs = 450;
        int64_t g_voiceDueMs = 0;
        uint32_t g_pickupPatched = 0u; // record 48 while it points at a preview's line
        int64_t g_pickupBackAt = 0;
        int g_lastLine = -1;

        uint32_t pickupRecord()
        {
            const uint32_t bank = kSdeBanks + kGeneBank * 0x20u;
            const int16_t count = static_cast<int16_t>(rd32(bank) & 0xFFFFu);
            const uint32_t list = rd32(bank + 4u);
            if (count <= static_cast<int16_t>(kPickupRecord) || !valid(list, static_cast<uint32_t>(count) * 0x30u))
                return 0u;
            const uint32_t r = list + kPickupRecord * 0x30u;
            const uint8_t type = *at(r + 6u);
            return (type == 0x31u || type == 0x30u) && (*at(r + 0xFu) & 0x80u) == 0u ? r : 0u;
        }
        void pointRecord(uint32_t record, uint8_t type, uint16_t line)
        {
            *at(record + 6u) = type;
            *at(record + 0x28u) = static_cast<uint8_t>(line);
            *at(record + 0x29u) = static_cast<uint8_t>(line >> 8);
        }
        // Record 48 back to the game's own pickup sound (onFrame, every frame on or off the screen, once its time is up).
        void pickupRecordBack()
        {
            if (!g_pickupPatched || nowMsSteady() < g_pickupBackAt)
                return;
            if (valid(g_pickupPatched, 0x30u) && *at(g_pickupPatched + 6u) == 0x30u)
                pointRecord(g_pickupPatched, 0x31u, kPickupOwnLine);
            g_pickupPatched = 0u;
        }

        void stopPreview(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_previewHandle)
                callGuest(rdram, ctx, runtime, kSeStop, {kSeManager, g_previewHandle});
            g_previewHandle = 0u;
        }

        void previewSound(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint16_t id)
        {
            stopPreview(rdram, ctx, runtime);
            if (id == kSePickupLine)
            {
                const uint32_t record = pickupRecord();
                if (!record)
                {
                    KM_INFO(Game, "options screen: Gene's sound bank not as expected, no voice preview");
                    return;
                }
                static std::mt19937 random{std::random_device{}()};
                int line = static_cast<int>(random() % kPositiveLines);
                if (line == g_lastLine)
                    line = (line + 1 + static_cast<int>(random() % (kPositiveLines - 1))) % kPositiveLines; // never twice
                g_lastLine = line;
                pointRecord(record, 0x30u, static_cast<uint16_t>(line));
                g_pickupPatched = record;
                g_pickupBackAt = nowMsSteady() + kRecordBackMs;
            }
            const uint32_t gene = rd32(kPlayer);
            if (id == kSePickupLine && gene >= 0x100000u && gene < PS2_RDRAM_SIZE) // in play: Gene's own call, as the game's
                callGuest(rdram, ctx, runtime, kSeCallObj, {kSeManager, 0u, id, gene, 0u, 0u, 0u, 0u}, &g_previewHandle);
            else
                callGuest(rdram, ctx, runtime, kSePlay, {kSeManager, 0u, id, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u}, &g_previewHandle);
            static bool logged[2] = {};
            if (!logged[id == kSePickupLine])
            {
                logged[id == kSePickupLine] = true;
                KM_INFO(Game, "options screen: volume preview 0x" << std::hex << id << std::dec << (g_previewHandle ? " plays" : " refused")
                                                                << (id == kSePickupLine ? (gene ? " (in play)" : " (title)") : ""));
            }
        }

        uint32_t idEntry(uint32_t self, int id) { return rd32(self + kIds + 4u * static_cast<uint32_t>(id)); }
        void setHidden(uint32_t entry, bool hidden)
        {
            if (!valid(entry, ent::kSize))
                return;
            const uint32_t flags = rd32(entry + ent::kFlags);
            wr32(entry + ent::kFlags, hidden ? (flags | kNoDraw) : (flags & ~kNoDraw));
        }

        // ---- the wall (prepared by a thread at start) ----------------------------------------------------------
        constexpr int kTexW = 512, kTexH = 512, kWallH = 448, kCtW = 64, kCtH = 1024;
        constexpr size_t kPayloadBytes = static_cast<size_t>(kCtW) * kCtH * 4u, kClutBytes = 1024u;
        constexpr int kHdScale = 6; // the full image: 3072x3072
        constexpr uint32_t kSampleAt[3] = {0x0u, 0x20000u, 0x3F000u};
        constexpr uint32_t kSampleBytes = 64u;

        struct Wall
        {
            std::atomic<bool> ready{false};
            std::mutex lock;            // prepare (a thread) against patchWall (the game thread)
            uint32_t payloadOffset = 0; // in the file
            std::vector<uint8_t> original, ours; // the payload (CT32 words)
            std::vector<uint8_t> previous;       // the last shape's (the aspect ratio changed while playing)
            std::atomic<uint32_t> published{0u}; // the prepare generation now shown
            // A new shape made while playing waits here until the screen may swap (not while it fades to black).
            std::vector<uint8_t> staged, stagedOriginal;
            uint32_t stagedOffset = 0;
            std::atomic<uint32_t> stagedGeneration{0u};
            bool warned = false;
        };
        Wall g_wall[2];
        std::atomic<uint32_t> g_wallGeneration{0u}; // a newer prepare (the aspect ratio changed again) wins
        std::mutex g_prepareMutex;                  // one prepare at a time
        fs::path g_exeDir;

        bool wallSwapAllowed(); // not while a change's fade is going to black (the screen stays as it is)

        bool sampleMatches(const uint8_t *ram, const std::vector<uint8_t> &payload)
        {
            for (uint32_t s : kSampleAt)
                if (std::memcmp(ram + s, payload.data() + s, kSampleBytes) != 0)
                    return false;
            return true;
        }

        // Game thread: the stand-in into the loaded file (the game uploads the texture from there every frame).
        void patchWall(int kind, uint32_t self)
        {
            Wall &w = g_wall[kind];
            if (!w.ready.load(std::memory_order_acquire))
                return;
            std::lock_guard<std::mutex> lock(w.lock);
            if (const uint32_t staged = w.stagedGeneration.load(std::memory_order_acquire);
                staged > w.published.load(std::memory_order_relaxed) && wallSwapAllowed())
            {
                w.previous = std::move(w.ours);
                w.ours = std::move(w.staged);
                w.original = std::move(w.stagedOriginal);
                w.payloadOffset = w.stagedOffset;
                w.published.store(staged, std::memory_order_release);
            }
            const uint32_t file = rd32(self + kFile);
            const uint32_t payload = file + w.payloadOffset;
            if (!valid(file) || !valid(payload, static_cast<uint32_t>(kPayloadBytes)))
                return;
            uint8_t *ram = at(payload);
            if (sampleMatches(ram, w.ours))
                return;
            if (!sampleMatches(ram, w.original) && (w.previous.empty() || !sampleMatches(ram, w.previous)))
            {
                if (!w.warned)
                    KM_WARN(Game, "options screen: the " << kKinds[kind].name << " backdrop is not where expected in RAM; the game's art stays");
                w.warned = true;
                return;
            }
            std::memcpy(ram, w.ours.data(), kPayloadBytes);
        }

        // The texture's place in the layout file: the file is a TBL (u32 count, u32 offsets, 4-byte tags) of TBLs; the
        // second holds the textures, the first of them (T32) the backdrop: a GIF packet with the 64x1024 CT32 image at
        // +0xE0 and its CLUT 0x100 bytes after it.
        bool findTexture(const std::vector<uint8_t> &file, uint32_t &header)
        {
            auto u32 = [&](size_t o) -> uint32_t {
                if (o + 4u > file.size())
                    return 0u;
                uint32_t v;
                std::memcpy(&v, file.data() + o, 4u);
                return v;
            };
            if (u32(0) < 2u)
                return false;
            const uint32_t textures = u32(8);
            if (u32(textures) < 1u)
                return false;
            header = textures + u32(textures + 4u);
            return u32(header + 4u) == 0x04000040u && header + 0xE0u + kPayloadBytes + 0x100u + kClutBytes <= file.size();
        }

        ::Image toRaylib(const hd_textures::Image &image)
        {
            ::Image out{};
            out.width = image.width;
            out.height = image.height;
            out.mipmaps = 1;
            out.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            out.data = MemAlloc(static_cast<unsigned int>(image.rgba.size()));
            std::memcpy(out.data, image.rgba.data(), image.rgba.size());
            return out;
        }

        // The texture's strip (rows 448..511) at the full image's scale: the pack's image of the original texture when
        // it is a PNG, else the disc's texels scaled up.
        ::Image stripImage(const std::string &originalName, const uint8_t *indices, const uint8_t *clut)
        {
            const fs::path pack = hd_textures::packFile(originalName);
            hd_textures::Image packed;
            if (!pack.empty() && pack.extension() == ".png" && hd_textures::loadPng(pack, packed) && packed.width >= kTexW &&
                packed.height >= kTexH)
            {
                ::Image image = toRaylib(packed);
                const int top = packed.height * kWallH / kTexH;
                ImageCrop(&image, Rectangle{0.0f, static_cast<float>(top), static_cast<float>(packed.width), static_cast<float>(packed.height - top)});
                ImageResize(&image, kTexW * kHdScale, (kTexH - kWallH) * kHdScale);
                return image;
            }
            hd_textures::Image strip;
            strip.width = kTexW;
            strip.height = kTexH - kWallH;
            strip.rgba.resize(static_cast<size_t>(strip.width) * strip.height * 4u);
            for (int i = 0; i < strip.width * strip.height; ++i)
            {
                const int k = indices[static_cast<size_t>(kWallH) * kTexW + i];
                const int slot = (k & 0xE7) | ((k & 0x08) << 1) | ((k & 0x10) >> 1); // CSM1
                std::memcpy(&strip.rgba[static_cast<size_t>(i) * 4u], clut + slot * 4, 4u);
            }
            ::Image image = toRaylib(strip);
            ImageResize(&image, kTexW * kHdScale, (kTexH - kWallH) * kHdScale);
            return image;
        }

        void prepareKind(int kind, const ::Image &standIn, const ::Image &full, const fs::path &cacheDir, std::vector<std::string> &keep,
                         uint32_t generation, bool live)
        {
            const Kind &k = kKinds[kind];
            const auto found = disc_files::find(k.file);
            std::vector<uint8_t> file;
            uint32_t header = 0;
            if (!found || !disc_files::read(*found, file) || !findTexture(file, header))
            {
                KM_WARN(Game, "options screen: " << k.file << " not readable; the " << k.name << " screen keeps the game's backdrop");
                return;
            }
            const uint8_t *payload = file.data() + header + 0xE0u;
            const uint8_t *clut = payload + kPayloadBytes + 0x100u;
            std::vector<uint8_t> indices(static_cast<size_t>(kTexW) * kTexH);
            hd_textures::unpack8(payload, kCtW, kCtH, kTexW, kTexH, indices.data());

            // The wall's texels: each pixel of the stand-in -> the nearest colour the original's screen part uses.
            bool used[256] = {};
            for (size_t i = 0; i < static_cast<size_t>(kTexW) * kWallH; ++i)
                used[indices[i]] = true;
            int rgb[256][3];
            for (int i = 0; i < 256; ++i)
            {
                const int slot = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
                for (int c = 0; c < 3; ++c)
                    rgb[i][c] = clut[slot * 4 + c];
            }
            std::vector<uint8_t> nearest(32u * 32u * 32u);
            for (int r = 0; r < 32; ++r)
                for (int g = 0; g < 32; ++g)
                    for (int b = 0; b < 32; ++b)
                    {
                        const int cr = r * 8 + 4, cg = g * 8 + 4, cb = b * 8 + 4;
                        int best = 0, bestD = 1 << 30;
                        for (int i = 0; i < 256; ++i)
                        {
                            if (!used[i])
                                continue;
                            const int dr = cr - rgb[i][0], dg = cg - rgb[i][1], db = cb - rgb[i][2];
                            const int d = 2 * dr * dr + 4 * dg * dg + 3 * db * db;
                            if (d < bestD)
                                bestD = d, best = i;
                        }
                        nearest[static_cast<size_t>((r << 10) | (g << 5) | b)] = static_cast<uint8_t>(best);
                    }
            std::vector<uint8_t> ours = indices;
            const auto *px = static_cast<const uint8_t *>(standIn.data);
            for (int i = 0; i < kTexW * kWallH; ++i)
            {
                const uint8_t *p = px + static_cast<size_t>(i) * 4u;
                ours[static_cast<size_t>(i)] = nearest[static_cast<size_t>(((p[0] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[2] >> 3))];
            }
            Wall &w = g_wall[kind];
            std::vector<uint8_t> packed(kPayloadBytes, 0u);
            hd_textures::pack8(ours.data(), kTexW, kTexH, kCtW, kCtH, packed.data());
            const std::string originalName = hd_textures::name8(payload, kCtW, kCtH, clut, kTexW, kTexH);
            const std::string name = hd_textures::name8(packed.data(), kCtW, kCtH, clut, kTexW, kTexH);
            if (generation != g_wallGeneration.load(std::memory_order_relaxed))
                return; // the aspect ratio changed again meanwhile
            const auto publish = [&] {
                {
                    std::lock_guard<std::mutex> lock(w.lock);
                    if (w.ready.load(std::memory_order_relaxed))
                        w.previous = std::move(w.ours);
                    w.original.assign(payload, payload + kPayloadBytes);
                    w.ours = std::move(packed);
                    w.payloadOffset = header + 0xE0u;
                }
                w.ready.store(true, std::memory_order_release);
                w.published.store(generation, std::memory_order_release);
            };
            // While playing (the aspect ratio changed) the new shape is staged once its full image is with the GS (it
            // caches a texture's replacement the first time it sees it: a stand-in shown first stayed low-res); the
            // screen swaps it in when it may (patchWall: behind the black of the change's fade).
            const auto stage = [&] {
                {
                    std::lock_guard<std::mutex> lock(w.lock);
                    w.staged = std::move(packed);
                    w.stagedOriginal.assign(payload, payload + kPayloadBytes);
                    w.stagedOffset = header + 0xE0u;
                }
                w.stagedGeneration.store(generation, std::memory_order_release);
            };
            // At start the stand-in goes up at once (the screen is not open yet; the full image follows).
            if (!live)
                publish();

            // The full image (kept between runs: its name follows the wall, the aspect ratio and the disc).
            const fs::path path = cacheDir / (name + ".png");
            keep.push_back(name + ".png");
            std::error_code ec;
            if (!fs::exists(path, ec))
            {
                const auto t0 = std::chrono::steady_clock::now();
                ::Image strip = stripImage(originalName, indices.data(), clut);
                hd_textures::Image image;
                image.width = kTexW * kHdScale;
                image.height = kTexH * kHdScale;
                image.rgba.assign(static_cast<size_t>(image.width) * image.height * 4u, 0u);
                const size_t wallBytes = static_cast<size_t>(image.width) * kWallH * kHdScale * 4u;
                std::memcpy(image.rgba.data(), full.data, wallBytes);
                for (size_t i = 3; i < wallBytes; i += 4)
                    image.rgba[i] = 0x80u; // opaque in the PS2's alpha scale
                std::memcpy(image.rgba.data() + wallBytes, strip.data, image.rgba.size() - wallBytes);
                UnloadImage(strip);
                if (!hd_textures::savePng(path, image))
                {
                    KM_WARN(Game, "options screen: could not write " << path.string() << "; the " << k.name << " wall stays at the PS2's resolution");
                    if (live && generation == g_wallGeneration.load(std::memory_order_relaxed))
                        stage();
                    return;
                }
                KM_INFO(Game, "options screen: the " << k.name << " wall written ("
                                                     << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()
                                                     << " ms)");
            }
            const std::u8string native = path.u8string();
            for (int tries = 0; tries < 2400; ++tries) // the GS may not be up yet (10 minutes)
            {
                if (GSPcsx2Backend::SetOption("texture_add", std::string(native.begin(), native.end()).c_str()))
                {
                    KM_INFO(Game, "options screen: the " << k.name << " wall is " << name);
                    if (live)
                    {
                        // The DLL takes the file at its next present: a few frames before the new stand-in goes up.
                        std::this_thread::sleep_for(std::chrono::milliseconds(150));
                        if (generation == g_wallGeneration.load(std::memory_order_relaxed))
                            stage();
                    }
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        }

        // live: the aspect ratio changed while playing (generation > 0). The cache keeps every shape until the next
        // start: the GS has the earlier shapes' images on its list and loads them by path (a removed one crashed it).
        void prepare(fs::path exeDir, float aspect, uint32_t generation, int first)
        {
            const bool live = generation != 0u;
            std::lock_guard<std::mutex> one(g_prepareMutex);
            if (generation != g_wallGeneration.load(std::memory_order_relaxed))
                return; // a newer shape is waiting
            const fs::path source = kamite::paths::resources() / "options" / "wall.jpg";
            std::ifstream in(source, std::ios::binary);
            std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            ::Image wall = bytes.empty() ? ::Image{} : LoadImageFromMemory(".jpg", bytes.data(), static_cast<int>(bytes.size()));
            if (!wall.data || wall.width < 16 || wall.height < 16)
            {
                KM_WARN(Game, "options screen: " << source.string() << " missing or unreadable; the game's backdrop stays");
                if (wall.data)
                    UnloadImage(wall);
                return;
            }
            ImageFormat(&wall, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            // The picture's shape out of the middle (the file is 32:9: K's 16:9 wall widened with its blank version);
            // wider than the file: all of it, stretched.
            const float width = std::min(static_cast<float>(wall.width), std::round(static_cast<float>(wall.height) * aspect));
            ImageCrop(&wall, Rectangle{std::floor(0.5f * (static_cast<float>(wall.width) - width)), 0.0f, width, static_cast<float>(wall.height)});
            ::Image standIn = ImageCopy(wall);
            ImageResize(&standIn, kTexW, kWallH);
            ImageResize(&wall, kTexW * kHdScale, kWallH * kHdScale);
            if (!disc_files::open())
            {
                KM_WARN(Game, "options screen: the disc's files are not readable; the game's backdrop stays");
                UnloadImage(standIn);
                UnloadImage(wall);
                return;
            }
            const fs::path cacheDir = exeDir / "cache" / "hd-options";
            std::error_code ec;
            fs::create_directories(cacheDir, ec);
            std::vector<std::string> keep;
            for (const int kind : {first, 1 - first}) // the screen that is up first (the fade waits for it)
                prepareKind(kind, standIn, wall, cacheDir, keep, generation, live);
            UnloadImage(standIn);
            UnloadImage(wall);
            // Images of other aspect ratios or walls go (at start only, before the GS has any of them).
            if (!live)
                for (const auto &entry : fs::directory_iterator(cacheDir, ec))
                    if (entry.is_regular_file(ec) && std::find(keep.begin(), keep.end(), entry.path().filename().string()) == keep.end())
                        fs::remove(entry.path(), ec);
        }

        // ---- layout --------------------------------------------------------------------------------------------
        float g_aspect = 4.0f / 3.0f;
        // A game screen's hint lines drawn as ours (showLineHints): on the overlay since the game frame stamped; onFrame
        // takes them off once a frame passes without them. Our own screens' sends take the overlay over (false).
        bool g_lineHintsShown = false;
        uint32_t g_lineHintsFrame = 0u, g_frameCount = 0u;
        const settings::Setting *g_pendingApply = nullptr; // saved, applied when the cursor leaves its row
        std::string g_pendingFrom;                         // its value before (back to it: nothing to apply)

        // A change behind the game's own screen fade (K, Nov 13: hides the swap and gives it time): to black, the
        // change, held until it is done (an aspect change: the screen's new wall up), back in. Menu input waits.
        enum class FadeStep
        {
            Idle,
            Out,
            Hold,
            In
        };
        struct FadeRun
        {
            FadeStep step = FadeStep::Idle;
            const settings::Setting *setting = nullptr; // the change, or
            bool restore = false;                       // RESTORE DEFAULTS, or
            std::vector<const settings::Setting *> preset; // a preset's changes (PRESETS)
            bool aspect = false;                        // it changes the aspect ratio: hold for the wall
            uint32_t generation = 0;                    // the wall's prepare to wait for
            bool api = false;                           // a graphics API switch is under way: hold for it
            int64_t stepMs = 0, readyMs = 0, apiMs = 0;
        };
        FadeRun g_fade;
        bool g_apiWatch = false; // a graphics API switch was asked for: graphicsApiSwitched() when it ends (EE thread)

        // ---- the screen ----------------------------------------------------------------------------------------
        struct Screen
        {
            uint32_t self = 0;
            int row = 0;
            uint32_t backdrop = 0; // its backdrop entry (left stretched over the picture)
            int confirmRow = -1;   // asking Yes / No for this row (-1 = not asking)
            bool confirmYes = false;
            bool quitArmed = false; // EXIT confirmed once: the help asks, a second confirm quits, Cancel takes it back
            bool inPage = false;   // the cursor is in the category's page (A in, B out; beside the list Right / Left too)
            int pageCursor = 0;    // its row (headers skipped)
            int pageScroll = 0;    // the first row shown
            bool inMapping = false; // CONTROLS > BUTTON MAPPING is open (B back to its row)
            uint8_t mapCursor = mapping_page::kNone; // its selected button (a place)
            mapping_page::Edit mapEdit;             // its drum and the armed second presses
            // ... as the keyboard's page (keys_page.h): opened so with the keyboard as the device in use (K, Nov 16).
            bool inKeys = false;
            int keysCursor = 0;
            keys_page::Mode keysMode = keys_page::Mode::Browse;
            std::chrono::steady_clock::time_point keysCaptureStart;
            // PRESETS (K, Nov 16): the carousel's preset (presets::kClassic.., kCustomSlot = CUSTOM), the turn under way,
            // and "Replace your custom settings?" (YES / NO, NO first).
            int presetShown = 0;
            int presetFrom = -1, presetDir = 0;
            std::chrono::steady_clock::time_point presetTurnStart;
            bool presetAsking = false, presetYes = false;
            // The mouse (optionsMouse; K, Nov 29): the list row and the hint it lights, and a drag under way (a slider's
            // row, or the scroll bar).
            int listLit = -1;
            int listPointed = -1; // the list row under the pointer, the cursor's own too (K, Nov 29: its move sound)
            int hintLit = -1; // an options_overlay::Target::Kind (Confirm, Cancel, Prev, Next, Reset)
            int dragRow = -1;
            bool dragScroll = false;
            bool mouseReset = false;      // the Reset hint clicked this move (BUTTON MAPPING's left face button, the keys' Delete)
            bool mouseBack = false;       // "< BACK" clicked this move (K, Nov 29): out of the screen
            bool keysWaitRelease = false; // a key capture ended: the mouse picks nothing until the left button is up
        };
        constexpr int kCustomSlot = presets::kCount; // CUSTOM's place in the carousel: after Sleazy Mode
        Screen g_screen[2];
        // The last L1 / R1 category switch, for the titles' slide (options_overlay View::titleDir): the row it left.
        struct TitleSwitch
        {
            int fromRow = -1;
            int dir = 0;
            std::chrono::steady_clock::time_point start;
        };
        TitleSwitch g_titleSwitch;
        GuestFunction g_original[2][5] = {}; // open, close, update, move, draw

        Screen &screenOf(int kind, uint32_t self)
        {
            Screen &s = g_screen[kind];
            if (s.self != self)
                s = Screen{self};
            return s;
        }

        int8_t mode(uint32_t self) { return static_cast<int8_t>(*at(self + kMode)); }

        // The backdrop: the full-screen entry at the layout's centre (the last of its entries in both files).
        uint32_t findBackdrop(uint32_t self)
        {
            const uint32_t entries = rd32(self + kLayoutEnt);
            const int32_t count = static_cast<int32_t>(rd32(self + kLayoutEntNum));
            if (!valid(entries) || count <= 0 || count > 256)
                return 0u;
            for (int32_t i = count - 1; i >= 0; --i)
            {
                const uint32_t e = entries + ent::kSize * static_cast<uint32_t>(i);
                if (std::fabs(rdF(e + kEntPosX) - 255.0f) < 2.0f && std::fabs(rdF(e + kEntPosY) - 223.0f) < 2.0f)
                    return e;
            }
            return 0u;
        }

        // ---- the settings (settings_table.cpp: the launcher draws the same list) --------------------------------
        fs::path g_iniPath;
        IniFile g_ini; // GHR.ini: read as the screen opens, every change saved at once

        // The game's own options, GHR.ini their one store (K): written into the game every frame they differ
        // (onFrame), so a loaded save's own values never stick.
        constexpr uint32_t kCoreSavePtr = 0x569B70u;   // cCoreSave *
        constexpr uint32_t kSaveStateBits = 0xBBAu;    // u16; bit 0 = the enemy life gauge hidden (cCoreSave_*StateBit0)
        constexpr uint32_t kSaveSoundMode = 0x170u;    // the saved sound mode (func_001F9E68 applies it after a load)
        constexpr uint32_t kSoundMode = 0x76A7A4u;     // the sound mode now (func_003756F0 reads it)
        constexpr uint32_t kSetSoundMode = 0x375700u;  // func_00375700(mode): 0 mono, 1 stereo, 2 Dolby Pro Logic II
        constexpr uint32_t kVibration = 0x5E85F8u;     // u8, 1 = on (the game's Restore Defaults, func_001672F0)
        std::atomic<bool> g_lifeGauge{true}, g_vibration{true};
        std::atomic<int> g_soundModeWanted{1};
        std::atomic<bool> g_reapplyVolumes{false};

        // The pad's raw button word (GameWork +0x08, pressed this frame; libpad's bytes 2..3 inverted): L1 / R1.
        constexpr uint32_t kPadPressed = game::GameWork::address(game::GameWork::kPadBtn);
        // The game's pad word holds the ps2x::iop::PadButton bits byte-swapped (0x04 L1, 0x08 R1, 0x80 square,
        // 0x8000 d-pad left).

        settings::Tab tabOf(Action action)
        {
            switch (action)
            {
            case Action::Controls:
                return settings::Tab::Controls;
            case Action::Display:
                return settings::Tab::Display;
            case Action::Graphics:
                return settings::Tab::Graphics;
            case Action::Interface:
                return settings::Tab::Interface;
            case Action::Gameplay:
                return settings::Tab::Gameplay;
            default:
                return settings::Tab::Sound;
            }
        }
        bool isCategory(Action action)
        {
            return action == Action::Controls || action == Action::Display || action == Action::Graphics ||
                   action == Action::Interface || action == Action::Gameplay || action == Action::Sound;
        }
        // A row with a page: the categories and PRESETS (its carousel).
        bool isPage(Action action) { return action == Action::Presets || isCategory(action); }

        // The pages (options_pages.cpp), from the GHR.ini read as the screen opened.
        using options_pages::firstOption;
        using options_pages::nextOption;
        using options_pages::PageData;
        PageData g_page;
        void buildPage(PageData &d, settings::Tab tab)
        {
            options_pages::buildPage(d, tab, g_ini, g_aspect,
                                     ps2_host_input::prompts::lastDevice() == ps2_host_input::prompts::Device::Keys);
        }

        // A changed setting takes effect at once (the game thread; the modules' own setters, as F2 uses them).
        void applyVolumes()
        {
            const auto percent = [](const char *key) {
                const settings::Setting *s = settings::find(key);
                return s ? std::atoi(settings::value(g_ini, *s).c_str()) : 100;
            };
            setVolumes(percent("MusicVolume"), percent("EffectsVolume"), percent("VoicesVolume"));
        }

        int soundModeIndex(const std::string &value)
        {
            const settings::Setting *s = settings::find("Mode");
            const int i = s ? settings::choiceIndex(*s, value) : -1;
            return i < 0 ? 1 : i; // mono 0, stereo 1, Pro Logic II 2: the game's own numbers
        }

        void readGameOptions()
        {
            const auto onOf = [](const char *key) {
                const settings::Setting *s = settings::find(key);
                return s ? settings::on(g_ini, *s) : true;
            };
            g_lifeGauge = onOf("EnemyLifeGauge");
            g_vibration = onOf("Vibration");
            if (const settings::Setting *s = settings::find("FpsCounter"))
                ps2_host_display::setFpsCounter(settings::on(g_ini, *s));
            const settings::Setting *mode = settings::find("Mode");
            g_soundModeWanted = soundModeIndex(mode ? settings::value(g_ini, *mode) : "stereo");
            ps2x::audio::setProLogicDecode(g_soundModeWanted == 2); // decoded for 4+ speakers (issue #18)
            applyVolumes();
        }

        int g_visibleKind = 0; // the screen up (pause / title): its wall is made first after an aspect change

        // Aspect Ratio while playing: the widescreen hooks, camera, HUD and display (widescreen.cpp), this screen's own
        // layout, a plain window's shape, and the wall made again in the new shape (a thread; the old one stays up
        // until it is ready).
        // The wall in a new shape (a thread); its generation.
        uint32_t startWallPrepare(float aspect)
        {
            const uint32_t generation = g_wallGeneration.fetch_add(1u) + 1u;
            if (!g_exeDir.empty())
                std::thread(prepare, g_exeDir, std::clamp(aspect, 1.0f, 4.0f), generation, g_visibleKind).detach();
            return generation;
        }

        bool g_wallStarted = false; // a change's fade already started the new wall (while going to black)

        void setAspectLive(const std::string &value)
        {
            setWidescreenAspect(value.c_str());
            g_aspect = std::clamp(aspectRatio(), 1.0f, 4.0f);
            ps2_host_display::requestWindowShape();
            if (!g_wallStarted)
                startWallPrepare(g_aspect);
            g_wallStarted = false;
        }

        // F11 (main thread) switched the window: saved as the Display Mode at the next game frame (onFrame).
        std::atomic<int> g_windowMode{-1};
        // F3 switched the FPS Counter (1 on, 0 off): saved the same way.
        std::atomic<int> g_fpsCounterKey{-1};
        void onWindowMode(int mode)
        {
            g_windowMode.store(mode, std::memory_order_relaxed);
        }

        // The setting's environment variable follows the change (main.cpp read GHR.ini into them at start): a test case
        // records the settings from there, and a change made here before recording was lost (Nov 13).
        void syncEnv(const settings::Setting &s)
        {
            const auto one = [](const char *section, const char *key) {
                if (const char *variable = iniEnvVariable(section, key))
                    setEnvValue(variable, g_ini.get(section, key, ""));
            };
            if (std::strcmp(s.key, "CameraPreset") == 0)
                for (const char *key : {"FieldOfView", "FightFieldOfView", "CameraZoomOut", "CameraTilt"})
                    one("Video", key);
            else if (std::strcmp(s.id, "DisplayMode") == 0)
                for (const char *key : {"StartFullscreen", "StartMaximized"})
                    one("Video", key);
            else if (*s.key)
                one(s.section, s.key);
        }

        void apply(const settings::Setting &s)
        {
            // The controller's Control Style / Switching: their data rows ([Game] ControlStyle / HoldMode /
            // PadStrafingTiger) applied.
            if (std::strcmp(s.id, "PadStyle") == 0 || std::strcmp(s.id, "Switching") == 0)
            {
                for (const char *data : {"ControlStyle", "HoldMode", "PadStrafingTiger"})
                    if (const settings::Setting *d = settings::find(data))
                        apply(*d);
                return;
            }
            syncEnv(s);
            const std::string id = s.id, value = settings::value(g_ini, s);
            const bool on = s.kind == settings::Kind::Toggle && settings::on(g_ini, s);
            if (id == "DisplayMode")
                ps2_host_display::requestMode(value == "fullscreen" ? 2 : value == "maximized" ? 1 : 0);
            else if (id == "AspectRatio")
                setAspectLive(value);
            else if (id == "InternalResolution")
                GSPcsx2Backend::SetScale(std::clamp(static_cast<float>(std::atof(value.c_str())), 1.0f, 8.0f));
            // GRAPHICS (claude/graphics-options.md): the renderer's own options, at its next frame.
            else if (id == "TextureFiltering")
                GSPcsx2Backend::SetOption("crunchy", value.c_str());
            else if (id == "TrilinearFiltering")
                GSPcsx2Backend::SetOption("trilinear", value.c_str());
            else if (id == "AnisotropicFiltering")
                GSPcsx2Backend::SetOption("anisotropy", value.c_str());
            else if (id == "AntiAliasing")
                GSPcsx2Backend::SetOption("fxaa", value.c_str());
            else if (id == "Brightness")
                GSPcsx2Backend::SetOption("brightness_percent", value.c_str());
            else if (id == "VSync")
            {
                GSPcsx2Backend::SetOption("vsync", value.c_str());
                ps2xSetVsyncLockWanted(value != "0"); // OFF: the display follows the game (EeScheduler.cpp)
            }
            else if (id == "GraphicsAPI")
            {
                if (GSPcsx2Backend::SetGraphicsApi(value.c_str()))
                    g_apiWatch = true;
                else
                    KM_WARN(Game, "options screen: the graphics API cannot change while running (an older pcsx2gs.dll?); "
                                  "it applies at the next start");
            }
            else if (id == "MenuButtons")
                menu_buttons::setStyle(value == "japanese" ? menu_buttons::Style::Japanese
                                       : value == "classic" ? menu_buttons::Style::Classic
                                                            : menu_buttons::Style::Western);
            else if (id == "CameraPreset" || id == "FieldOfView" || id == "FightFieldOfView" || id == "CameraZoomOut" ||
                     id == "CameraTilt" || id == "SteadyIdleCamera" || id == "SeeThrough" ||
                     id == "DepthOfField")
                reloadCameraSettings();
            else if (id == "HudLayout")
                hud::requestLayout(value == "4:3" ? 1 : 0);
            else if (id == "MenuLayout")
                hud::requestMenuMode(value == "stretch" ? 1 : 0);
            else if (id == "SwayBar")
                setSwayBar(on);
            else if (id == "FpsCounter")
                ps2_host_display::setFpsCounter(on);
            else if (id == "ReplacementTextures")
            {
                if (on != hd_textures::packOn())
                    hd_textures::setPackOn(on);
            }
            else if (id == "ButtonPrompts")
            {
                prompt_hd::setChoice(static_cast<prompt_hd::Choice>(std::max(settings::choiceIndex(s, value), 0)));
                button_prompts::requestRebuild();
            }
            else if (id == "Fps60")
                requestFps60(on);
            else if (id == "L3Dash")
                setL3Dash(on);
            else if (id == "ControlStyle")
            {
                modern::setHold(value == "hold");
                modern::setModern(value == "modern" || value == "hold");
            }
            else if (id == "LeftStickDeadzone" || id == "RightStickDeadzone")
                ps2_host_input::setStickDeadzone(id == "LeftStickDeadzone" ? 0 : 1, std::atoi(value.c_str()));
            else if (id == "SwapSticks")
                ps2_host_input::setSwapSticks(on);
            else if (id == "MashAssist")
                mash_assist::setEnabled(on);
            else if (id == "HoldMode")
                modern::setHoldCam(value == "cam");
            else if (id == "PadStrafingTiger")
                modern::setPadTiger(on);
            else if (id == "ModernAuto" || id == "ModernAutoHold")
                modern::setAuto(on);
            else if (id == "KbmControlStyle")
            {
                modern::setKbmTiger(value == "tiger");
                modern::setKbmModern(value == "modern" || value == "tiger");
            }
            else if (id == "KbmModernAuto")
                modern::setKbmAuto(on);
            else if (id == "MouseCamera")
                modern::setMouseCamera(on);
            else if (id == "TrackpadTango")
                modern::setTrackpadTango(on);
            else if (id == "CameraInvertY")
                modern::setInvertY(on);
            else if (id == "BallBusterWomen")
                setBallBusterWomen(on);
            else if (id == "TensionPlacable")
                setTensionPlacable(on);
            else if (id == "OffTheCuff")
                setOffTheCuff(on);
            else if (id == "RouletteTimer")
                setRouletteTimerDouble(value == "double");
            else if (id == "RouletteRatchet")
                setRouletteRatchet(on);
            else if (id == "RouletteTargetCycle")
                setRouletteTargetCycle(on);
            else if (id == "RouletteInvert")
                setRouletteInvert(on);
            else if (id == "RouletteNoOrbs")
                setRouletteNoOrbs(on);
            else if (id == "LiftChairs")
                setLiftChairs(on); // the next room's chairs
            else if (id == "StyleSwitching")
                style_presets::setEnabled(on);
            else if (id == "StyleSignal")
                style_presets::setSignal(on);
            else if (id == "BuckBreaker")
                buck_breaker::setEnabled(on);
            else if (id == "SprintTraversal")
                sprint_traversal::setEnabled(on);
            else if (id == "NpcPoses")
                npc_poses::setEnabled(on);
            else if (id == "Money")
                bone_tweaks::setMoney(static_cast<float>(std::atof(value.c_str())) / 100.0f);
            else if (id == "Cash")
                bone_tweaks::setCash(static_cast<float>(std::atof(value.c_str())) / 100.0f);
            else if (id == "EnemyLifeGauge" || id == "Vibration" || id == "Mode")
                readGameOptions(); // onFrame writes them into the game
            else if (id == "MusicVolume" || id == "EffectsVolume" || id == "VoicesVolume")
            {
                applyVolumes();
                g_reapplyVolumes = true; // the playing streams ask again (onFrame, with the game's registers)
            }
        }

        // Left / right (dir -1 / +1) on a page's row; ok: A on it (toggles flip, choices go round, sliders stay).
        // Returns true when the value changed (saved and applied).
        bool commit(const settings::Setting &s, const std::string &before, const std::string &value);

        bool change(const PageData &d, int row, int dir, bool ok)
        {
            if (row < 0 || row >= static_cast<int>(d.rows.size()) || !d.setting[static_cast<size_t>(row)])
                return false;
            const settings::Setting &s = *d.setting[static_cast<size_t>(row)];
            const options_overlay::PageRow &r = d.rows[static_cast<size_t>(row)];
            const std::string before = settings::value(g_ini, s);
            std::string value;
            switch (s.kind)
            {
            case settings::Kind::Toggle:
            {
                const bool now = settings::on(g_ini, s);
                const bool next = ok ? !now : dir < 0; // ON is on the left
                if (next == now)
                    return false;
                value = next ? "1" : "0";
                break;
            }
            case settings::Kind::Slider:
            {
                if (ok)
                    return false;
                const int next = std::clamp(r.choice + dir, 0, s.valueCount - 1);
                if (next == r.choice)
                    return false;
                value = std::to_string(s.values[next]);
                break;
            }
            case settings::Kind::Choice:
            {
                if (s.gameSlider)
                {
                    if (ok)
                        return false;
                    const int next = r.choice + dir;
                    if (next < 0 || next >= r.valueCount)
                        return false;
                    value = std::to_string(r.values[next]);
                    break;
                }
                const int n = s.choiceCount, now = settings::choiceIndex(s, settings::value(g_ini, s));
                // < value > lists go round (more than three, or gameList: Control Style, Switching, Texture Filtering; K,
                // Nov 29: every carousel wraps); ones shown in a row stop at their ends.
                const bool wrap = ok || n > 3 || s.gameList;
                int next = now < 0 ? (dir < 0 ? n - 1 : 0) : now + (ok ? 1 : dir);
                next = wrap ? (next % n + n) % n : std::clamp(next, 0, n - 1);
                if (next == now)
                    return false;
                value = s.choices[next].value;
                break;
            }
            case settings::Kind::Custom: // Display Mode: its choices in a row (two keys)
            {
                const int n = s.choiceCount, now = settings::choiceIndex(s, settings::value(g_ini, s));
                if (n <= 0)
                    return false;
                int next = ((now < 0 ? 0 : now + (ok ? 1 : dir)) % n + n) % n; // a < value > list: goes round
                for (int skip = 0; skip < n && s.choices[next].planned; ++skip) // "(planned)": the launcher's only
                    next = ((next + (ok ? 1 : dir)) % n + n) % n;
                if (next == now || s.choices[next].planned)
                    return false;
                value = s.choices[next].value;
                break;
            }
            }
            return commit(s, before, value);
        }

        // The value written, saved and applied (at once, or when the cursor leaves the row).
        bool commit(const settings::Setting &s, const std::string &before, const std::string &value)
        {
            settings::write(g_ini, s, value); // Camera & FOV, Display Mode, Control Style / Switching: several keys
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
            if (s.applyOnLeave)
            {
                // A rebuild: once, behind a fade, when the cursor leaves the row (K, Nov 13).
                if (g_pendingApply != &s)
                    g_pendingFrom = before;
                g_pendingApply = &s;
            }
            else
                apply(s);
            return true;
        }

        // The mouse (K, Nov 29): a word of a row's choices shown side by side picked (index as the page shows them:
        // a toggle's ON, OFF; a choice's own order), or a slider's stop. False when it is the value already.
        bool pick(const PageData &d, int row, int index)
        {
            if (row < 0 || row >= static_cast<int>(d.rows.size()) || !d.setting[static_cast<size_t>(row)])
                return false;
            const settings::Setting &s = *d.setting[static_cast<size_t>(row)];
            const options_overlay::PageRow &r = d.rows[static_cast<size_t>(row)];
            const std::string before = settings::value(g_ini, s);
            std::string value;
            if (s.kind == settings::Kind::Toggle && (index == 0 || index == 1))
                value = index == 0 ? "1" : "0";
            else if (s.kind == settings::Kind::Slider && index >= 0 && index < s.valueCount)
                value = std::to_string(s.values[index]);
            else if (s.kind == settings::Kind::Choice && s.gameSlider && r.values && index >= 0 && index < r.valueCount)
                value = std::to_string(r.values[index]);
            else if (s.kind == settings::Kind::Choice && !s.gameSlider && index >= 0 && index < s.choiceCount)
                value = s.choices[index].value;
            else
                return false;
            if (index == r.choice || value == before)
                return false;
            return commit(s, before, value);
        }

        // The row's change waiting for the cursor to leave it (Aspect Ratio, Internal Resolution, Post Effects), at once
        // (the screen is closing: the game's own closing fade covers it).
        void flushPending()
        {
            if (const settings::Setting *s = g_pendingApply)
            {
                g_pendingApply = nullptr;
                if (settings::value(g_ini, *s) != g_pendingFrom)
                    apply(*s);
            }
        }

        int64_t nowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // Our own black over everything (the overlay; the game's fade object is not drawn over this screen): the
        // game's menu fade time, 15 frames at 30.
        constexpr int64_t kFadeMs = 500;

        float blackout()
        {
            const float t = std::clamp(static_cast<float>(nowMs() - g_fade.stepMs) / static_cast<float>(kFadeMs), 0.0f, 1.0f);
            switch (g_fade.step)
            {
            case FadeStep::Out:
                return t;
            case FadeStep::Hold:
                return 1.0f;
            case FadeStep::In:
                return 1.0f - t;
            default:
                return 0.0f;
            }
        }

        bool wallSwapAllowed() { return g_fade.step != FadeStep::Out; }

        // To black, the screen as it is (K, Nov 13); an aspect change starts its new wall at once, so the black waits
        // for as little as it can.
        void beginFade(const settings::Setting *setting, bool restore, const char *newAspect)
        {
            g_fade = FadeRun{};
            g_fade.setting = setting;
            g_fade.restore = restore;
            g_fade.step = FadeStep::Out;
            g_fade.stepMs = nowMs();
            if (newAspect)
            {
                g_fade.aspect = true;
                g_fade.generation = startWallPrepare(parseAspectSetting(newAspect));
                g_wallStarted = true;
            }
        }

        // The cursor left a row with a change waiting: the fade starts (nothing to do if it is back to its value).
        void leavePending(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const settings::Setting *s = g_pendingApply;
            g_pendingApply = nullptr;
            if (!s || settings::value(g_ini, *s) == g_pendingFrom)
                return;
            const std::string value = settings::value(g_ini, *s);
            beginFade(s, false, std::strcmp(s->id, "AspectRatio") == 0 ? value.c_str() : nullptr);
            (void)rdram, (void)ctx, (void)runtime;
        }

        void restoreDefaults();

        // A graphics API switch ended. If the API asked for could not start, the one before runs again (the DLL put it
        // back): GHR.ini and the row say so too, and a notice tells the player (K, Nov 13).
        void graphicsApiSwitched()
        {
            g_apiWatch = false;
            const int result = GSPcsx2Backend::GraphicsApiResult();
            const settings::Setting *api = settings::find("GraphicsAPI");
            if (!api)
                return;
            const std::string wanted = settings::value(g_ini, *api);
            const char *wantedName = wanted == "vulkan" ? "Vulkan" : "DX11";
            if (result > 0)
            {
                KM_INFO(Game, "options screen: graphics API " << (result == 2 ? "already " : "now ") << wantedName);
                return;
            }
            if (result < 0)
            {
                KM_WARN(Game, "options screen: the graphics API switch to " << wantedName << " failed and nothing is drawn");
                return;
            }
            const std::string running = wanted == "vulkan" ? "dx11" : "vulkan";
            g_ini.set(api->section, api->key, running);
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
            syncEnv(*api);
            const std::string note = std::string(wantedName) + " could not start. Still using " +
                                     (running == "vulkan" ? "Vulkan" : "DX11") + ".";
            ps2x::menu::notify(note, 4.0f);
            KM_WARN(Game, "options screen: " << note);
        }

        // Each frame of the screen while a fade runs (its input waits). Each wait has a ceiling, so the menu never
        // stays dark.
        void stepFade(int kind, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int64_t now = nowMs();
            switch (g_fade.step)
            {
            case FadeStep::Idle:
                return;
            case FadeStep::Out:
                if (now - g_fade.stepMs < kFadeMs)
                    return;
                // Black: the change (an aspect change's wall was started with the fade).
                if (g_fade.restore)
                    restoreDefaults();
                else if (!g_fade.preset.empty())
                    for (const settings::Setting *setting : g_fade.preset)
                        apply(*setting);
                else if (g_fade.setting)
                    apply(*g_fade.setting);
                g_wallStarted = false;
                g_fade.api = GSPcsx2Backend::GraphicsApiBusy();
                g_fade.step = FadeStep::Hold;
                g_fade.stepMs = now;
                g_fade.readyMs = 0;
                g_fade.apiMs = 0;
                return;
            case FadeStep::Hold:
            {
                bool ready = now - g_fade.stepMs >= 300; // the renderer's rebuild is done by its next present
                if (g_fade.aspect)
                {
                    // The screen's new wall swapped in (patchWall, now that it may), and a moment for its full image.
                    if (g_fade.readyMs == 0 && g_wall[kind].published.load(std::memory_order_acquire) >= g_fade.generation)
                        g_fade.readyMs = now;
                    ready = (g_fade.readyMs != 0 && now - g_fade.readyMs >= 250) || now - g_fade.stepMs >= 4000;
                }
                if (g_fade.api)
                {
                    // The new device and renderer up in their new window, and a moment for the wall's image to load
                    // again (the replacements are read anew).
                    if (g_fade.apiMs == 0 && !GSPcsx2Backend::GraphicsApiBusy())
                    {
                        g_fade.apiMs = now;
                        if (g_apiWatch)
                            graphicsApiSwitched();
                    }
                    ready = ready && ((g_fade.apiMs != 0 && now - g_fade.apiMs >= 400) || now - g_fade.stepMs >= 10000);
                }
                if (!ready)
                    return;
                g_fade.step = FadeStep::In;
                g_fade.stepMs = now;
                return;
            }
            case FadeStep::In:
                if (now - g_fade.stepMs >= kFadeMs)
                    g_fade = FadeRun{};
                return;
            }
        }

        // RESTORE DEFAULTS: every setting the screen shows back to its shipped default.
        // A setting RESTORE DEFAULTS would change that rebuilds something (the fade ones), or nullptr.
        const settings::Setting *restoreNeedsFade()
        {
            for (size_t i = 0; i < settings::kSettingCount; ++i)
            {
                const settings::Setting &s = settings::kSettings[i];
                if (s.live && s.applyOnLeave && settings::value(g_ini, s) != s.fallback)
                    return &s;
            }
            return nullptr;
        }

        void restoreDefaults()
        {
            g_pendingApply = nullptr; // everything is applied below
            for (size_t i = 0; i < settings::kSettingCount; ++i)
            {
                const settings::Setting &s = settings::kSettings[i];
                if (s.live && *s.key)
                    g_ini.set(s.section, s.key, s.fallback);
                else if (s.live && std::strcmp(s.id, "DisplayMode") == 0)
                    settings::writeDisplayMode(g_ini, s.fallback);
            }
            g_ini.save();
            for (size_t i = 0; i < settings::kSettingCount; ++i)
                if (settings::kSettings[i].live)
                    apply(settings::kSettings[i]);
            ps2_host_input::controls::requestControllerReset(0); // the button mapping too (K, Nov 13)
            ps2_host_input::controls::requestKeyboardReset(0);   // and the keyboard's (K, Nov 16: its new layout)
            KM_INFO(Game, "options screen: every setting back to its default");
        }

        // PRESETS: a preset written to GHR.ini and applied live, behind one fade when it rebuilds something (an aspect
        // change, as RESTORE DEFAULTS does). Intro Skipper and Hard-On take effect at the next start.
        void applyPreset(int preset)
        {
            const std::vector<const settings::Setting *> changed = presets::write(g_ini, preset);
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
            std::vector<const settings::Setting *> live;
            bool rebuild = false;
            const settings::Setting *aspect = settings::find("AspectRatio");
            bool aspectChanged = false;
            for (const settings::Setting *setting : changed)
            {
                if (!setting->live)
                    continue;
                live.push_back(setting);
                rebuild = rebuild || setting->applyOnLeave;
                aspectChanged = aspectChanged || setting == aspect;
            }
            if (rebuild)
            {
                const std::string newAspect = aspectChanged ? settings::value(g_ini, *aspect) : std::string();
                beginFade(nullptr, false, aspectChanged ? newAspect.c_str() : nullptr);
                g_fade.preset = std::move(live);
            }
            else
                for (const settings::Setting *setting : live)
                    apply(*setting);
            KM_INFO(Game, "options screen: preset " << presets::text(preset).name << " (" << changed.size() << " settings changed)");
        }

        // Keeps the page's cursor among the rows shown.
        void scrollToCursor(Screen &s, const PageData &d)
        {
            s.pageScroll = std::clamp(s.pageScroll, 0, std::max(static_cast<int>(d.rows.size()) - 1, 0));
            if (s.pageCursor < s.pageScroll)
            {
                s.pageScroll = s.pageCursor;
                // a header right above the first option stays in view with it
                if (s.pageScroll > 0 && d.rows[static_cast<size_t>(s.pageScroll - 1)].header)
                    --s.pageScroll;
            }
            while (s.pageScroll < s.pageCursor && s.pageCursor >= s.pageScroll + options_overlay::pageRowsShown(d.page, s.pageScroll))
                ++s.pageScroll;
        }

        // ---- the overlay (options_overlay.cpp) ----------------------------------------------------------------
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
        options_overlay::Targets g_targets; // what the mouse can point at in the last list sent (optionsMouse)
        std::vector<Pcsx2GsScreenItem> g_items;
        std::string g_strings;
#endif

        // The confirm / cancel hints' images: the menu buttons (menu_buttons' style) in the prompts' art set and
        // bindings (button_prompts), looked up again only when one of those changes.
        struct HintArt
        {
            menu_buttons::Style style = menu_buttons::Style::Western;
            button_prompts::MenuArt art;
            bool made = false;
            std::string confirm[2], cancel, l1, r1;
        };
        HintArt g_hintArt;

        const HintArt &hintArt()
        {
            const menu_buttons::Style style = menu_buttons::style();
            button_prompts::MenuArt art = button_prompts::menuArt();
            if (!art.known) // prompts off or not built yet: the PlayStation buttons in their places
                art = button_prompts::MenuArt{false, prompt_hd::Set::PlayStation, "A", "B", "Y", "LB", "RB"};
            HintArt &h = g_hintArt;
            if (h.made && h.style == style && h.art.set == art.set && h.art.cross == art.cross && h.art.circle == art.circle &&
                h.art.triangle == art.triangle && h.art.l1 == art.l1 && h.art.r1 == art.r1)
                return h;
            const auto file = [&](const std::string &label)
            {
                const std::u8string path = prompt_hd::artFile(art.set, label).u8string();
                return std::string(path.begin(), path.end());
            };
            h.style = style;
            h.art = art;
            h.made = true;
            // Western: the cross confirms, the circle cancels; Japanese the other way round; Classic as the US release:
            // circle and cross confirm (the load menu's order: cross first), triangle cancels.
            h.confirm[0] = style == menu_buttons::Style::Japanese ? file(art.circle) : file(art.cross);
            h.confirm[1] = style == menu_buttons::Style::Classic ? file(art.circle) : std::string();
            h.cancel = style == menu_buttons::Style::Western ? file(art.circle)
                       : style == menu_buttons::Style::Japanese ? file(art.cross)
                                                                : file(art.triangle);
            // The category scroller's keys are Q / E on the keyboard whatever else L1 / R1 have in the menus (K, Nov 29:
            // the menus' R1 showed the play key kept there, R).
            const bool keys = art.set == prompt_hd::Set::Keyboard;
            h.l1 = file(keys ? std::string("Q") : art.l1);
            h.r1 = file(keys ? std::string("E") : art.r1);
            KM_INFO(Game, "options screen: hints in " << prompt_hd::setName(art.set) << " art (" << menu_buttons::styleName(style)
                                                      << " menu buttons)");
            return h;
        }

        // ---- CONTROLS > BUTTON MAPPING (mapping_page.h; claude/button-mapping.md) ----------------------------------
        mapping_page::PageData g_mapping;
        mapping_page::State g_mappingState; // as buildMapping last read it
        std::chrono::steady_clock::time_point g_drumClock; // the drum's last turn step (sendOverlay)
        std::map<std::string, mapping_page::PadArt> g_padArt; // by pad name, loaded on first use

        // The controller's prompt set (the page is for the controller whatever was pressed last): [Game] ButtonPrompts,
        // or with Auto the pad's type, as button_prompts picks it for a controller.
        const char *mappingSetFolder()
        {
            namespace bindings = ps2_host_input::prompts;
            switch (prompt_hd::choice())
            {
            case prompt_hd::Choice::Xbox: return "xbox360";
            case prompt_hd::Choice::PlayStation: return "ps3";
            case prompt_hd::Choice::Nintendo: return "switch";
            case prompt_hd::Choice::Steam: return "steamdeck";
            default: break;
            }
            switch (bindings::padStyle())
            {
            case bindings::PadStyle::PlayStation: return "ps3";
            case bindings::PadStyle::Nintendo: return "switch";
            case bindings::PadStyle::Steam: return "steamdeck";
            default: return "xbox360";
            }
        }

        // What is on each button now: player 1's controller bindings as the prompts read them (the first controller
        // binding of each PS2 button), and the extra buttons (Select, the paddles: ps2_host_input::extra). The page edits
        // only clean layouts (each of the ten remappable buttons carrying exactly one of their ten PS2 buttons, each of
        // those with exactly one controller binding besides the extra buttons' copies); anything else was set in the
        // launcher: read-only.
        mapping_page::State mappingState()
        {
            namespace bindings = ps2_host_input::prompts;
            namespace extra = ps2_host_input::extra;
            const bindings::Snapshot snapshot = bindings::snapshot();
            const extra::State extras = extra::state();
            mapping_page::State state;
            for (uint8_t place = 0; place < mapping_page::kRemappable; ++place)
            {
                const uint8_t first = menu_buttons::inputOnPlace(snapshot, place);
                state.onPlace[place] = first < mapping_page::kRemappable ? first : mapping_page::kNone;
                const uint8_t second = first == 0xFFu ? 0xFFu : menu_buttons::inputOnPlace(snapshot, place, static_cast<uint8_t>(first + 1u));
                if (first >= mapping_page::kRemappable || second != 0xFFu || snapshot.controllerCount[place] != 1u + extras.copies[place])
                    state.readOnly = true; // a button with two PS2 buttons, none, or one with a second controller binding
            }
            for (int i = 0; i < mapping_page::kExtraCount; ++i)
            {
                state.extras[static_cast<size_t>(i)].command = static_cast<mapping_page::Command>(extras.command[static_cast<size_t>(i)]);
                state.extras[static_cast<size_t>(i)].copy = extras.copy[static_cast<size_t>(i)] < mapping_page::kRemappable
                                                                ? extras.copy[static_cast<size_t>(i)]
                                                                : mapping_page::kNone;
            }
            state.paddles = extra::paddles();
            state.r3QuickTurn = extras.r3QuickTurn;
            return state;
        }

        mapping_page::Options mappingOptions()
        {
            mapping_page::Options options = mapping_page::optionsFrom(g_ini);
            options.menuStyle = static_cast<int>(menu_buttons::style());
            return options;
        }

        void buildMapping(const Screen &s)
        {
            const std::string folder = mappingSetFolder(), pad = mapping_page::padFor(folder);
            const fs::path artDir = kamite::paths::resources() / "options" / "mapping";
            auto found = g_padArt.find(pad);
            if (found == g_padArt.end())
            {
                std::string error;
                found = g_padArt.emplace(pad, mapping_page::PadArt{}).first;
                const std::u8string path = (artDir / ("pad_" + pad + ".txt")).u8string();
                if (!mapping_page::loadArt(std::string(path.begin(), path.end()), found->second, error))
                    KM_WARN(Game, "options screen: button mapping art not loaded: " << error);
            }
            const mapping_page::Options options = mappingOptions();
            const std::u8string dir = artDir.u8string(), root = kamite::paths::programDir().u8string(); // the folder resources/ is in
            g_mappingState = mappingState();
            mapping_page::build(g_mapping, found->second, std::string(dir.begin(), dir.end()), std::string(root.begin(), root.end()),
                                folder, g_mappingState, options, s.mapCursor, s.mapEdit);
        }

        // ---- CONTROLS > BUTTON MAPPING with the keyboard (keys_page.h) -------------------------------------------
        keys_page::PageData g_keys;

        void buildKeys(const Screen &s)
        {
            namespace pr = ps2_host_input::prompts;
            const pr::Snapshot snapshot = pr::snapshot();
            // Each row's key as prompt_art names it (the pack's file names follow those).
            const auto label = [](const pr::Binding &b) -> std::string {
                if (b.type == pr::Type::Key)
                    return prompt_art::keyLabel(b.code).compact;
                if (b.type == pr::Type::Mouse)
                    return prompt_art::mouseLabel(b.code).compact;
                return {};
            };
            static constexpr const char *kInputs[pr::InputCount] = {
                "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3", "R3", "Start", "Select",
                "Up", "Down", "Left", "Right", "LUp", "LDown", "LLeft", "LRight", "RUp", "RDown", "RLeft", "RRight"};
            std::map<std::string, std::string> labels;
            for (int i = 0; i < pr::InputCount; ++i)
                labels[kInputs[i]] = label(snapshot.keys[static_cast<size_t>(i)]);
            labels["DodgeModifier"] = label(snapshot.dodgeModifier);
            const auto art = [](const std::string &name) {
                const std::u8string path = prompt_hd::artFile(prompt_hd::Set::Keyboard, name).u8string();
                return std::string(path.begin(), path.end());
            };
            const std::u8string dir = (kamite::paths::resources() / "options" / "mapping").u8string();
            keys_page::build(g_keys, labels, art, std::string(dir.begin(), dir.end()), keys_page::optionsFrom(g_ini), s.keysCursor,
                             s.keysMode, art("Del"));
        }

        // The keyboard's page: the arrows / WASD between the rows, confirm waits for the key that becomes the row's
        // (the game gets nothing meanwhile; Esc cancels, so does 10 s of nothing), Delete twice resets the keyboard and
        // mouse, cancel back to the BUTTON MAPPING row. Any other press disarms a waiting second press.
        void keysInput(Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            buildKeys(s);
            namespace pc = ps2_host_input::controls;
            if (s.keysMode == keys_page::Mode::Capture)
            {
                std::string binding;
                const int result = pc::captureResult(binding);
                const bool late = std::chrono::steady_clock::now() - s.keysCaptureStart > std::chrono::seconds(10);
                if (result == 1 && s.keysCursor >= 0 && s.keysCursor < static_cast<int>(g_keys.defs.size()))
                {
                    pc::requestKeyBind(0, g_keys.defs[static_cast<size_t>(s.keysCursor)].key, binding);
                    s.keysMode = keys_page::Mode::Browse;
                    sound(rdram, ctx, runtime, kSeOk);
                }
                else if (result == 2 || late)
                {
                    if (late)
                        pc::cancelKeyCapture();
                    s.keysMode = keys_page::Mode::Browse;
                    sound(rdram, ctx, runtime, kSeBack);
                }
                return;
            }
            const bool reset = ps2_host_input::takeMenuDelete() || std::exchange(s.mouseReset, false); // Delete, or the Reset hint
            const keys_page::Mode was = s.keysMode;
            s.keysMode = keys_page::Mode::Browse; // any press but the second one disarms
            if ((pressed & kCancel) != 0u && (pressed & kOk) == 0u)
            {
                s.inMapping = false;
                s.inKeys = false;
                sound(rdram, ctx, runtime, kSeBack);
                return;
            }
            if (reset)
            {
                if (was == keys_page::Mode::ResetArmed)
                {
                    pc::requestKeyboardReset(0);
                    sound(rdram, ctx, runtime, kSeOk);
                }
                else
                {
                    s.keysMode = keys_page::Mode::ResetArmed;
                    sound(rdram, ctx, runtime, kSeMove);
                }
                return;
            }
            if (pressed & kOk)
            {
                if (s.keysCursor < 0 || s.keysCursor >= static_cast<int>(g_keys.defs.size()) ||
                    g_keys.defs[static_cast<size_t>(s.keysCursor)].fixed)
                    return;
                pc::beginKeyCapture();
                s.keysMode = keys_page::Mode::Capture;
                s.keysCaptureStart = std::chrono::steady_clock::now();
                sound(rdram, ctx, runtime, kSeOk);
                return;
            }
            const int dy = (repeat & kUp) ? -1 : (repeat & kDown) ? 1 : 0;
            const int dx = dy != 0 ? 0 : (repeat & kLeft) ? -1 : (repeat & kRight) ? 1 : 0;
            if (dx == 0 && dy == 0)
            {
                if (pressed == 0u)
                    s.keysMode = was; // nothing pressed: still waiting
                return;
            }
            const int next = keys_page::move(g_keys, s.keysCursor, dx, dy);
            if (next != s.keysCursor)
            {
                s.keysCursor = next;
                sound(rdram, ctx, runtime, kSeMove);
            }
        }

        // BUTTON MAPPING follows the device in use (K, Nov 16): a key or a controller button pressed on one page shows
        // the other at once (not while a key is awaited or the drum is open).
        bool mappingDeviceChanged(const Screen &s)
        {
            const bool keys = ps2_host_input::prompts::lastDevice() == ps2_host_input::prompts::Device::Keys;
            return keys != s.inKeys && s.keysMode != keys_page::Mode::Capture && !s.mapEdit.drum;
        }
        void swapMappingPage(Screen &s)
        {
            if (!s.inKeys)
            {
                s.inKeys = true;
                s.keysCursor = 0;
                s.keysMode = keys_page::Mode::Browse;
                (void)ps2_host_input::takeMenuDelete();
                buildKeys(s);
            }
            else
            {
                s.inKeys = false;
                s.mapEdit = mapping_page::Edit{};
                buildMapping(s);
                s.mapCursor = mapping_page::firstLine(g_mapping);
            }
        }

        // The pad on the page (K, Nov 13-14): d-pad / stick between the lines (the columns' and the paddles'); A opens
        // the drum (up / down turn it, A swaps or, on an extra button, assigns; B closes); the left face button Reset
        // (twice); B back to the BUTTON MAPPING row. Any other press disarms a waiting second press.
        void mappingInput(Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            mapping_page::Edit &e = s.mapEdit;
            buildMapping(s);
            const mapping_page::State &state = g_mappingState;
            const mapping_page::Options options = mappingOptions();
            if (e.drum)
            {
                int start = 0;
                const std::vector<mapping_page::DrumEntry> entries = mapping_page::drumEntries(state, options, s.mapCursor, start);
                const int n = static_cast<int>(entries.size());
                if (n == 0 || state.readOnly)
                    e.drum = false;
                else if ((pressed & kCancel) != 0u && (pressed & kOk) == 0u)
                {
                    e.drum = false;
                    sound(rdram, ctx, runtime, kSeBack);
                }
                else if (pressed & kOk)
                {
                    const mapping_page::DrumEntry picked = entries[static_cast<size_t>(((e.target % n) + n) % n)];
                    if (picked.r3Turn >= 0)
                        ps2_host_input::extra::requestR3QuickTurn(0, picked.r3Turn == 1); // Hold: R3's own line
                    else if (const int extra = mapping_page::extraIndex(s.mapCursor); extra >= 0)
                        ps2_host_input::extra::requestAssign(0, static_cast<ps2_host_input::extra::Button>(extra),
                                                             static_cast<ps2_host_input::extra::Command>(picked.command),
                                                             picked.input < mapping_page::kRemappable ? picked.input
                                                                                                      : ps2_host_input::extra::kNoCopy);
                    else
                    {
                        const uint8_t own = s.mapCursor < mapping_page::kRemappable ? state.onPlace[s.mapCursor] : mapping_page::kNone;
                        if (own < mapping_page::kRemappable && picked.input < mapping_page::kRemappable && picked.input != own)
                            ps2_host_input::controls::requestControllerSwap(0, own, picked.input);
                    }
                    e.drum = false;
                    sound(rdram, ctx, runtime, kSeOk);
                }
                else if (repeat & (kUp | kDown))
                {
                    e.target += (repeat & kUp) ? -1 : 1;
                    sound(rdram, ctx, runtime, kSeTick);
                }
                return;
            }
            uint16_t pad = 0;
            std::memcpy(&pad, at(kPadPressed), sizeof(pad));
            // The left face button: the square (the menu layer: the controller's default layout), byte-swapped from
            // ps2x::iop order into the game's pad word (0x80 square, 0x8000 d-pad left: the iop's Square bit is the game's Left).
            const uint16_t iopBit = ps2x::iop::PadButton::Square;
            const uint16_t resetBit = static_cast<uint16_t>((iopBit >> 8) | (iopBit << 8));
            const mapping_page::Armed armed = e.armed;
            e.armed = mapping_page::Armed::None; // any press but the second one disarms
            if ((pressed & kCancel) != 0u && (pressed & kOk) == 0u)
            {
                s.inMapping = false;
                sound(rdram, ctx, runtime, kSeBack);
                return;
            }
            const bool mouseReset = std::exchange(s.mouseReset, false); // the Reset hint clicked
            if (((resetBit != 0u && (pad & resetBit) != 0u) || mouseReset) && (pressed & (kOk | kCancel)) == 0u)
            {
                if (armed == mapping_page::Armed::Reset)
                {
                    ps2_host_input::controls::requestControllerReset(0);
                    sound(rdram, ctx, runtime, kSeOk);
                }
                else
                {
                    e.armed = mapping_page::Armed::Reset;
                    sound(rdram, ctx, runtime, kSeMove);
                }
                return;
            }
            if (state.readOnly)
            {
                if (pressed == 0u && pad == 0u)
                    e.armed = armed; // nothing pressed: still waiting
                return;
            }
            if (s.mapCursor == mapping_page::kNone)
                s.mapCursor = mapping_page::firstLine(g_mapping);
            if (pressed & kOk)
            {
                int start = 0;
                if (mapping_page::drumEntries(state, options, s.mapCursor, start).empty())
                    return; // a fixed line
                e.drum = true;
                e.target = start;
                e.pos = static_cast<float>(start);
                g_drumClock = std::chrono::steady_clock::now();
                sound(rdram, ctx, runtime, kSeOk);
                return;
            }
            const int dy = (repeat & kUp) ? -1 : (repeat & kDown) ? 1 : 0;
            const int dx = dy != 0 ? 0 : (repeat & kLeft) ? -1 : (repeat & kRight) ? 1 : 0;
            if (dx == 0 && dy == 0)
            {
                if (pressed == 0u && pad == 0u)
                    e.armed = armed; // nothing pressed: still waiting
                return;
            }
            const uint8_t next = mapping_page::move(g_mapping, s.mapCursor, dx, dy);
            if (next != s.mapCursor)
            {
                s.mapCursor = next;
                sound(rdram, ctx, runtime, kSeMove);
            }
        }

        // ---- PRESETS (claude/presets-design.md) ---------------------------------------------------------------
        // The photos (the pause menu's Olivia pictures from the player's disc, decoded once into cache/presets; never
        // shipped): by carousel slot, CUSTOM last. A path is set once its file is written.
        std::array<std::string, presets::kCount + 1> g_presetPhoto;

        void preparePresetPhotos(const fs::path &exeDir)
        {
            const fs::path dir = exeDir / "cache" / "presets";
            std::error_code ec;
            fs::create_directories(dir, ec);
            for (int slot = 0; slot <= presets::kCount; ++slot)
            {
                const presets::Text &text = presets::text(slot < presets::kCount ? slot : presets::kCustom);
                char name[32];
                std::snprintf(name, sizeof(name), "photo_%02d.png", text.photo);
                const fs::path path = dir / name;
                if (!fs::exists(path, ec))
                {
                    std::vector<uint8_t> tm2;
                    hd_textures::Image image;
                    const auto file = disc_files::open() ? disc_files::find(presets::photoPath(text.photo)) : std::nullopt;
                    if (!file || !disc_files::read(*file, tm2) || !presets::decodePhoto(tm2, image.width, image.height, image.rgba) ||
                        !hd_textures::savePng(path, image))
                    {
                        KM_WARN(Game, "options screen: the " << text.name << " preset's photo (" << presets::photoPath(text.photo)
                                                             << ") could not be read; its page shows none");
                        continue;
                    }
                }
                const std::u8string native = path.u8string();
                g_presetPhoto[static_cast<size_t>(slot)] = std::string(native.begin(), native.end());
            }
        }

        int presetOfSlot(int slot) { return slot >= presets::kCount ? presets::kCustom : slot; }
        int slotOfPreset(int preset) { return preset < 0 ? kCustomSlot : preset; }

        // The carousel's text fitted to the screen (fitPresetText), kept while the slot and the aspect stay.
        struct PresetText
        {
            int slot = -1;
            float aspect = 0.0f;
            options_overlay::PresetFit fit;
        };
        PresetText g_presetText[presets::kCount + 1];
        const options_overlay::PresetFit &presetFit(int slot)
        {
            PresetText &t = g_presetText[std::clamp(slot, 0, static_cast<int>(presets::kCount))];
            if (t.slot != slot || t.aspect != g_aspect)
            {
                const presets::Text &text = presets::text(presetOfSlot(slot));
                t.fit = options_overlay::fitPresetText(text.tagline, text.band, g_aspect, presetOfSlot(slot) != presets::kCustom);
                t.slot = slot;
                t.aspect = g_aspect;
            }
            return t.fit;
        }

        options_overlay::PresetsView g_presetsView;
        options_overlay::Page g_presetsPage{"PRESETS", nullptr, 0};

        // The carousel as shown: the preset in use while the page is not open, else the one turned to.
        void buildPresetsView(const Screen &s)
        {
            const int now = presets::current(g_ini);
            const int slot = s.inPage ? s.presetShown : slotOfPreset(now);
            const presets::Text &text = presets::text(presetOfSlot(slot));
            const options_overlay::PresetFit &fit = presetFit(slot);
            options_overlay::PresetsView &v = g_presetsView;
            v = options_overlay::PresetsView{};
            v.name = text.title;
            v.art = g_presetPhoto[static_cast<size_t>(slot)].c_str();
            v.artAspect = presets::kPhotoAspect;
            v.inUse = slot == slotOfPreset(now);
            v.tagline = text.tagline;
            v.help = fit.band.c_str();
            v.helpCap = fit.bandCap;
            v.taglineCap = fit.taglineCap;
            v.asking = s.inPage && s.presetAsking;
            v.yes = s.presetYes;
            v.question = "Replace your custom settings?";
            if (s.inPage && s.presetDir != 0 && s.presetFrom >= 0)
            {
                const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - s.presetTurnStart).count() /
                                options_overlay::kPresetTurnSeconds;
                if (t < 1.0f)
                {
                    v.fromName = presets::text(presetOfSlot(s.presetFrom)).title;
                    v.fromArt = g_presetPhoto[static_cast<size_t>(s.presetFrom)].c_str();
                    v.turnDir = s.presetDir;
                    v.turnT = t;
                }
            }
        }

        // Into the carousel, on the preset in use (CUSTOM while the settings match none).
        void openPresets(Screen &s)
        {
            s.inPage = true;
            s.presetShown = slotOfPreset(presets::current(g_ini));
            s.presetFrom = -1;
            s.presetDir = 0;
            s.presetAsking = false;
            s.presetYes = false;
        }

        void sendOverlay(int kind, Screen &s, float fade)
        {
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
            const Kind &k = kKinds[kind];
            options_overlay::View view;
            view.aspect = g_aspect;
            view.fade = fade;
            view.pause = kind == kPause;
            view.rows = k.text;
            view.rowCount = k.rowCount;
            view.cursor = s.row;
            view.confirmRow = s.confirmRow;
            view.confirmYes = s.confirmYes;
            view.helpOverride = s.quitArmed ? kQuitQuestion : nullptr;
            if (s.confirmRow >= 0)
                view.question = k.actions[s.confirmRow] == Action::ResetGame ? kResetQuestion : kRestoreQuestion;
            // The category under the cursor: beside the list on 16:10 and wider (names only until it is opened), in its
            // place when open on a narrower screen.
            if (isCategory(k.actions[s.row]))
            {
                buildPage(g_page, tabOf(k.actions[s.row]));
                view.page = &g_page.page;
                view.inPage = s.inPage;
                view.pageCursor = s.inPage ? s.pageCursor : -1;
                view.pageScroll = s.inPage ? s.pageScroll : 0;
            }
            else if (k.actions[s.row] == Action::Presets)
            {
                buildPresetsView(s);
                view.page = &g_presetsPage;
                view.presets = &g_presetsView;
                view.inPage = s.inPage;
            }
            const HintArt &hints = hintArt();
            view.confirmHint.art[0] = hints.confirm[0].c_str();
            view.confirmHint.art[1] = hints.confirm[1].c_str();
            view.confirmHint.word = "Confirm";
            view.cancelHint.art[0] = hints.cancel.c_str();
            view.cancelHint.word = "Cancel";
            // The mouse's lights (optionsMouse).
            using Target = options_overlay::Target;
            view.listLit = s.listLit;
            view.confirmHint.lit = s.hintLit == static_cast<int>(Target::Kind::Confirm);
            view.cancelHint.lit = s.hintLit == static_cast<int>(Target::Kind::Cancel);
            view.prevHint.lit = s.hintLit == static_cast<int>(Target::Kind::Prev);
            view.nextHint.lit = s.hintLit == static_cast<int>(Target::Kind::Next);
            view.resetLit = s.hintLit == static_cast<int>(Target::Kind::Reset);
            {
                const ps2_host_input::MenuPointer pointer = ps2_host_input::menuPointer();
                view.back = pointer.active && pointer.shown; // the mouse in use (K, Nov 29: not for the pad's cursor to pass)
                view.backLit = view.back && s.hintLit == static_cast<int>(Target::Kind::Back);
            }
            // An open page: L1 / R1 beside its title with the neighbouring categories (none past the ends: L1 / R1 stop).
            if (s.inPage && g_titleSwitch.dir != 0 && g_titleSwitch.fromRow >= 0 && g_titleSwitch.fromRow < k.rowCount)
            {
                const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_titleSwitch.start).count() /
                                options_overlay::kTitleSwitchSeconds;
                if (t < 1.0f)
                {
                    view.titleFrom = k.text[g_titleSwitch.fromRow].name;
                    view.titleDir = g_titleSwitch.dir;
                    view.titleT = t;
                }
                else
                    g_titleSwitch = TitleSwitch{};
            }
            if (s.inPage)
            {
                if (s.row > 0 && isPage(k.actions[s.row - 1]))
                {
                    view.prevHint.art[0] = hints.l1.c_str();
                    view.prevHint.word = k.text[s.row - 1].name;
                }
                if (s.row + 1 < k.rowCount && isPage(k.actions[s.row + 1]))
                {
                    view.nextHint.art[0] = hints.r1.c_str();
                    view.nextHint.word = k.text[s.row + 1].name;
                }
            }
            if (s.inMapping && s.inKeys)
            {
                buildKeys(s);
                view.keys = &g_keys.view;
            }
            else if (s.inMapping)
            {
                // The drum turns toward its item (eased, frame-rate free); the page is drawn from where it has got to.
                mapping_page::Edit &e = s.mapEdit;
                const auto now = std::chrono::steady_clock::now();
                const float dt = std::min(std::chrono::duration<float>(now - g_drumClock).count(), 0.1f);
                g_drumClock = now;
                const float gap = static_cast<float>(e.target) - e.pos;
                e.pos = std::fabs(gap) < 0.002f ? static_cast<float>(e.target) : e.pos + gap * (1.0f - std::exp(-18.0f * dt));
                buildMapping(s);
                view.mapping = &g_mapping.view;
            }
            options_overlay::build(view, g_items, g_strings, &g_targets);
            if (const float black = blackout(); black > 0.0f)
                options_overlay::appendBlackout(black, g_items); // over everything, the menu as it is
            GSPcsx2Backend::SetScreen(g_items.data(), static_cast<uint32_t>(g_items.size()), g_strings.data(),
                                      static_cast<uint32_t>(g_strings.size()));
            g_lineHintsShown = false; // the overlay is the OPTIONS screen's now
#else
            (void)kind, (void)s, (void)fade;
#endif
        }

        void clearOverlay() { GSPcsx2Backend::SetScreen(nullptr, 0u, nullptr, 0u); }

        // How much of the picture the game's fade lets through (1 = none drawn, 0 = black): our text fades with it.
        float screenFade()
        {
            if ((*at(kFade + 0x1Cu) & 1u) == 0u)
                return 1.0f;
            uint16_t time, count;
            std::memcpy(&time, at(kFade + 0x18u), sizeof(time));
            std::memcpy(&count, at(kFade + 0x1Au), sizeof(count));
            const float from = static_cast<float>(rd32(kFade + 0x10u) >> 24), to = static_cast<float>(rd32(kFade + 0x14u) >> 24);
            const float t = time ? std::min(1.0f, static_cast<float>(count) / static_cast<float>(time)) : 1.0f;
            return 1.0f - std::clamp((from + (to - from) * t) / 128.0f, 0.0f, 1.0f);
        }

        // The page beside the list (16:10 and wider): Right opens a category, Left at a row's left end comes back.
        bool splitView() { return g_aspect >= options_overlay::kSplitAspect; }

        // Whether Left has nowhere further to go on a page's row (K, Nov 14): a row with no value (BUTTON MAPPING), a
        // toggle on ON, a slider at its lowest, choices shown side by side on the first. Lists that go round (< value >)
        // never end.
        bool atLeftEnd(const PageData &d, int row)
        {
            if (row < 0 || row >= static_cast<int>(d.rows.size()) || d.rows[static_cast<size_t>(row)].header)
                return false;
            const settings::Setting *setting = d.setting[static_cast<size_t>(row)];
            if (!setting)
                return true;
            const options_overlay::PageRow &r = d.rows[static_cast<size_t>(row)];
            switch (setting->kind)
            {
            case settings::Kind::Toggle:
                return settings::on(g_ini, *setting);
            case settings::Kind::Slider:
                return r.choice <= 0;
            case settings::Kind::Choice:
                if (setting->gameSlider)
                    return r.choice <= 0;
                // A < value > list goes round (K, Nov 26: Control Style, Texture Filtering): Left never leaves it.
                return !setting->gameList && setting->choiceCount <= 3 &&
                       settings::choiceIndex(*setting, settings::value(g_ini, *setting)) == 0;
            case settings::Kind::Custom:
                return false;
            }
            return false;
        }

        // Into the page of the category under the cursor (OK; Right too beside the list, K, Nov 14), its first option.
        void enterPage(int kind, Screen &s, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const Kind &k = kKinds[kind];
            if (k.actions[s.row] == Action::Presets)
            {
                openPresets(s);
                sound(rdram, ctx, runtime, kSeOk);
                return;
            }
            if (!isCategory(k.actions[s.row]))
                return;
            buildPage(g_page, tabOf(k.actions[s.row]));
            const int first = firstOption(g_page);
            if (first < 0)
                return;
            s.inPage = true;
            s.pageCursor = first;
            s.pageScroll = 0;
            sound(rdram, ctx, runtime, kSeOk);
        }

        // A value changed: the move sound, or the volume slider's preview at the new volume.
        void changedSound(const PageData &d, int row, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const settings::Setting *setting = row >= 0 && row < static_cast<int>(d.setting.size()) ? d.setting[static_cast<size_t>(row)] : nullptr;
            if (setting && std::strcmp(setting->id, "EffectsVolume") == 0)
                previewSound(rdram, ctx, runtime, kSeSpank);
            else if (setting && std::strcmp(setting->id, "VoicesVolume") == 0)
            {
                // K (Nov 16): held, a line a step hitched; the line waits until the slider is let go (previewVoiceLater).
                stopPreview(rdram, ctx, runtime);
                g_voiceDueMs = nowMsSteady() + kVoiceSettleMs;
                sound(rdram, ctx, runtime, kSeMove);
            }
            else
                sound(rdram, ctx, runtime, kSeMove);
        }

        void switchCategory(int kind, Screen &s, int step, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

        // LB / RB in an open page (the menu layer: the controller's default layout, byte-swapped from ps2x::iop order
        // into the game's pad word): the neighbouring category's page, PRESETS included. True when one was pressed.
        bool shoulderSwitch(int kind, Screen &s, uint16_t pad, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const auto gameBit = [](uint16_t iop) { return static_cast<uint16_t>((iop >> 8) | (iop << 8)); };
            const uint16_t lb = gameBit(ps2x::iop::PadButton::L1);
            const uint16_t rb = gameBit(ps2x::iop::PadButton::R1);
            if ((pad & (lb | rb)) == 0u)
                return false;
            switchCategory(kind, s, (pad & rb) ? 1 : -1, rdram, ctx, runtime);
            return true;
        }

        // An open page's neighbouring category (step -1 / +1; L1 / R1, their hints by mouse): none past the ends.
        void switchCategory(int kind, Screen &s, int step, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const Kind &k = kKinds[kind];
            const int next = s.row + step;
            if (next >= 0 && next < k.rowCount && isPage(k.actions[next]))
            {
                g_titleSwitch = TitleSwitch{s.row, step, std::chrono::steady_clock::now()};
                s.row = next;
                if (k.actions[s.row] == Action::Presets)
                    openPresets(s);
                else
                {
                    buildPage(g_page, tabOf(k.actions[s.row]));
                    s.pageCursor = std::max(firstOption(g_page), 0);
                    s.pageScroll = 0;
                }
                sound(rdram, ctx, runtime, kSeBack); // the swoosh, as left / right on the title screen (K, Nov 14)
            }
        }

        // The carousel (K, Nov 16): left / right turn it (round, CUSTOM after Sleazy Mode only while the settings are
        // custom), A uses the preset turned to (nothing on the one in use; from custom settings it asks first, NO
        // selected), LB / RB the neighbouring category, B back to the list.
        void presetsInput(int kind, Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int now = presets::current(g_ini);
            if (s.presetAsking)
            {
                if ((pressed & (kOk | kCancel)) == kCancel || ((pressed & kOk) && !s.presetYes))
                {
                    s.presetAsking = false;
                    sound(rdram, ctx, runtime, kSeBack);
                }
                else if (pressed & kOk)
                {
                    s.presetAsking = false;
                    sound(rdram, ctx, runtime, kSeOk);
                    applyPreset(presetOfSlot(s.presetShown));
                }
                else if ((repeat & kLeft) && !s.presetYes)
                {
                    s.presetYes = true;
                    sound(rdram, ctx, runtime, kSeMove);
                }
                else if ((repeat & kRight) && s.presetYes)
                {
                    s.presetYes = false;
                    sound(rdram, ctx, runtime, kSeMove);
                }
                return;
            }
            if ((pressed & kCancel) != 0u && (pressed & kOk) == 0u)
            {
                s.inPage = false;
                sound(rdram, ctx, runtime, kSeBack);
                return;
            }
            uint16_t pad = 0;
            std::memcpy(&pad, at(kPadPressed), sizeof(pad));
            if (shoulderSwitch(kind, s, pad, rdram, ctx, runtime))
                return;
            const int slots = now == presets::kCustom ? kCustomSlot + 1 : presets::kCount;
            if (s.presetShown >= slots)
                s.presetShown = 0; // CUSTOM went away (a preset was used)
            const int dir = (repeat & kLeft) ? -1 : (repeat & kRight) ? 1 : 0;
            if (dir != 0)
            {
                s.presetFrom = s.presetShown;
                s.presetShown = ((s.presetShown + dir) % slots + slots) % slots;
                s.presetDir = dir;
                s.presetTurnStart = std::chrono::steady_clock::now();
                sound(rdram, ctx, runtime, kSeMove);
            }
            else if (pressed & kOk)
            {
                if (s.presetShown == slotOfPreset(now))
                    return; // the one in use
                sound(rdram, ctx, runtime, kSeOk);
                if (now == presets::kCustom)
                {
                    s.presetAsking = true;
                    s.presetYes = false;
                }
                else
                    applyPreset(presetOfSlot(s.presetShown));
            }
        }

        // The pad inside a page: up / down between options (round the ends), left / right change the value (saved and
        // applied at once; Left past a row's left end goes back beside the list), A steps it on, L1 / R1 the
        // neighbouring category, B back to the list.
        void pageInputMoves(int kind, Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const Kind &k = kKinds[kind];
            buildPage(g_page, tabOf(k.actions[s.row]));
            if (g_page.rows.empty() || firstOption(g_page) < 0)
            {
                s.inPage = false;
                return;
            }
            if (s.pageCursor >= static_cast<int>(g_page.rows.size()) || g_page.rows[static_cast<size_t>(s.pageCursor)].header)
                s.pageCursor = firstOption(g_page); // a sub-option above went away
            uint16_t pad = 0;
            std::memcpy(&pad, at(kPadPressed), sizeof(pad));
            if ((pressed & kCancel) != 0u && (pressed & kOk) == 0u)
            {
                s.inPage = false;
                sound(rdram, ctx, runtime, kSeBack);
                return;
            }
            if (shoulderSwitch(kind, s, pad, rdram, ctx, runtime))
                return;
            int move = 0;
            if (repeat & kUp)
                move = -1;
            else if (repeat & kDown)
                move = 1;
            if (move != 0)
            {
                // Round from the last option to the first and back (K, Nov 14).
                int next = nextOption(g_page, s.pageCursor, move);
                if (next < 0)
                    next = move > 0 ? firstOption(g_page) : nextOption(g_page, static_cast<int>(g_page.rows.size()), -1);
                if (next >= 0 && next != s.pageCursor)
                {
                    s.pageCursor = next;
                    sound(rdram, ctx, runtime, kSeMove);
                }
            }
            else if ((pressed & kOk) && s.pageCursor == g_page.mappingRow && g_page.mappingRow >= 0 &&
                     ps2_host_input::prompts::lastDevice() == ps2_host_input::prompts::Device::Keys)
            {
                s.inMapping = true; // the keyboard's page (K, Nov 16), the cursor on its first row
                s.inKeys = true;
                s.keysCursor = 0;
                s.keysMode = keys_page::Mode::Browse;
                (void)ps2_host_input::takeMenuDelete(); // a Delete pressed elsewhere does not arm its Reset
                buildKeys(s);
                sound(rdram, ctx, runtime, kSeOk);
                return;
            }
            else if ((pressed & kOk) && s.pageCursor == g_page.mappingRow && g_page.mappingRow >= 0)
            {
                s.inMapping = true; // BUTTON MAPPING: its own page, the cursor on its first line (top left)
                s.inKeys = false;
                s.mapEdit = mapping_page::Edit{};
                buildMapping(s);
                s.mapCursor = mapping_page::firstLine(g_mapping);
                sound(rdram, ctx, runtime, kSeOk);
                return;
            }
            else if ((pressed & kOk) && change(g_page, s.pageCursor, 1, true))
                sound(rdram, ctx, runtime, kSeMove);
            else if ((pressed & kLeft) && splitView() && atLeftEnd(g_page, s.pageCursor))
            {
                s.inPage = false; // Left at the row's left end: back to the list (K, Nov 14)
                sound(rdram, ctx, runtime, kSeBack);
                return;
            }
            else if ((repeat & kLeft) && change(g_page, s.pageCursor, -1, false))
                changedSound(g_page, s.pageCursor, rdram, ctx, runtime);
            else if ((repeat & kRight) && change(g_page, s.pageCursor, 1, false))
                changedSound(g_page, s.pageCursor, rdram, ctx, runtime);
            buildPage(g_page, tabOf(k.actions[s.row])); // the change may add or drop sub-options
            if (s.pageCursor >= static_cast<int>(g_page.rows.size()))
                s.pageCursor = std::max(firstOption(g_page), 0);
            scrollToCursor(s, g_page);
        }

        // A change waiting for the cursor to leave its row is applied once it has (another row, category or the list).
        void pageInput(int kind, Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int row = s.row, cursor = s.pageCursor;
            if (kKinds[kind].actions[s.row] == Action::Presets)
                presetsInput(kind, s, pressed, repeat, rdram, ctx, runtime);
            else
                pageInputMoves(kind, s, pressed, repeat, rdram, ctx, runtime);
            if (!s.inPage || s.row != row || s.pageCursor != cursor)
                leavePending(rdram, ctx, runtime);
        }

        // OK on a row.
        void act(int kind, Screen &s, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const Kind &k = kKinds[kind];
            const uint32_t self = s.self;
            switch (k.actions[s.row])
            {
            case Action::LoadGame:
                sound(rdram, ctx, runtime, kSeOk);
                wr32(self + kResult, static_cast<uint32_t>(kResultLoad));
                break;
            case Action::ResetGame:
            case Action::Restore: // Yes / No first (No selected)
                sound(rdram, ctx, runtime, kSeOk);
                s.confirmRow = s.row;
                s.confirmYes = false;
                break;
            case Action::Exit: // the first confirm asks (K, Nov 26); moveHook quits on the second
                sound(rdram, ctx, runtime, kSeOk);
                if (caseRun())
                    wr32(self + kResult, static_cast<uint32_t>(kResultBack));
                else
                    s.quitArmed = true;
                break;
            default: // a category: its page
                enterPage(kind, s, rdram, ctx, runtime);
                break;
            }
        }

        // The Yes / No beside RESET GAME or RESTORE DEFAULTS.
        void confirm(int kind, Screen &s, uint64_t pressed, uint64_t repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const Kind &k = kKinds[kind];
            if ((pressed & (kOk | kCancel)) == kCancel || ((pressed & kOk) && !s.confirmYes))
            {
                sound(rdram, ctx, runtime, kSeBack);
                s.confirmRow = -1;
            }
            else if (pressed & kOk)
            {
                sound(rdram, ctx, runtime, kSeOk);
                if (k.actions[s.confirmRow] == Action::ResetGame)
                    wr32(s.self + kResult, static_cast<uint32_t>(kResultReset));
                else if (restoreNeedsFade())
                {
                    // One fade round the whole reset when it rebuilds something (K, Nov 13).
                    const settings::Setting *aspect = settings::find("AspectRatio");
                    g_pendingApply = nullptr;
                    beginFade(nullptr, true,
                              aspect && settings::value(g_ini, *aspect) != aspect->fallback ? aspect->fallback : nullptr);
                }
                else
                    restoreDefaults();
                s.confirmRow = -1;
            }
            else if ((repeat & kLeft) && !s.confirmYes)
            {
                s.confirmYes = true;
                sound(rdram, ctx, runtime, kSeMove);
            }
            else if ((repeat & kRight) && s.confirmYes)
            {
                s.confirmYes = false;
                sound(rdram, ctx, runtime, kSeMove);
            }
        }

        // Mouse on the OPTIONS screen (K, Nov 29; claude/menu-mouse.md "OPTIONS screen"). Every target is a click item
        // of menu_mouse's (no left click holds the game's OK): hovering a row of the open page (or a Yes / No) moves the
        // cursor there; hovering a list row or a hint lights it; a click on a list row is OK on it (a category opens its
        // page); on a page shown beside the list, a click opens it at that row. The words of choices side by side pick
        // theirs, < / > step, a slider's bar sets the stop under the pointer and follows a drag, the scroll bar scrolls
        // (the cursor kept among the rows shown), the hints are their buttons. The wheel steps the d-pad (rows only) and
        // the right click is cancel (ps2_host_input). BUTTON MAPPING (K, Nov 29): hover a label moves the cursor, a
        // click opens its drum, a click on a drum's item picks it (the wheel turns it: the d-pad); the keyboard's page:
        // hover a row, a click waits for its key (the mouse picks nothing while it waits, nor until the left button is
        // up after: that click may be the binding); the Reset hint is the reset button (twice); PRESETS: < / > turn,
        // the name / photo uses it (or opens the carousel beside the list), Yes / No while it asks. pressed / repeat:
        // the menu's command words for this move (buttons OR'd in).
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
        void optionsMouse(int kind, Screen &s, uint64_t &pressed, uint64_t &repeat, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            using T = options_overlay::Target;
            const Kind &k = kKinds[kind];
            const bool category = isCategory(k.actions[s.row]);
            const bool presetsPage = k.actions[s.row] == Action::Presets;
            s.mouseReset = false; // set and taken within one move
            constexpr int kMax = 128;
            std::array<menu_mouse::Rect, kMax> rects{};
            bool clicks[kMax] = {};
            int which[kMax] = {};
            int n = 0;
            // The parts first (a word, an arrow, a bar, the hints), the rows' bands after: the first hit wins.
            for (int pass = 0; pass < 2; ++pass)
                for (size_t i = 0; i < g_targets.list.size() && n < kMax; ++i)
                {
                    const T &t = g_targets.list[i];
                    const bool band = t.kind == T::Kind::ListRow || t.kind == T::Kind::PageRow;
                    if (band != (pass == 1))
                        continue;
                    menu_mouse::Rect r;
                    if (t.first >= 0)
                    {
                        float box[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                        bool any = false;
                        for (int item = t.first; item <= t.last; ++item)
                        {
                            float w[4];
                            if (!GSPcsx2Backend::ScreenItemRect(static_cast<uint32_t>(item), w))
                                continue;
                            box[0] = std::fmin(box[0], w[0]), box[1] = std::fmin(box[1], w[1]);
                            box[2] = std::fmax(box[2], w[2]), box[3] = std::fmax(box[3], w[3]);
                            any = true;
                        }
                        if (!any || !menu_mouse::fromWindow(rdram, box, r))
                            continue;
                    }
                    else
                        r = menu_mouse::fromPicture(rdram, t.x0, t.y0, t.x1, t.y1);
                    rects[static_cast<size_t>(n)] = r;
                    clicks[n] = true;
                    which[n] = static_cast<int>(i);
                    ++n;
                }
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects.data(), n, clicks);
            if (!h.active)
            {
                s.listLit = s.listPointed = s.hintLit = s.dragRow = -1;
                s.dragScroll = false;
                return;
            }
            // A key awaited: the clicks are bindings. After it, nothing until the left button is up (the binding click).
            if (s.inMapping && s.inKeys && s.keysMode == keys_page::Mode::Capture)
                s.keysWaitRelease = true;
            if (s.keysWaitRelease)
            {
                if (!h.leftDown && !(s.inMapping && s.inKeys && s.keysMode == keys_page::Mode::Capture))
                    s.keysWaitRelease = false;
                s.listLit = s.hintLit = -1;
                return;
            }
            const T *t = h.item >= 0 && h.item < n ? &g_targets.list[static_cast<size_t>(which[h.item])] : nullptr;
            if (category)
                buildPage(g_page, tabOf(k.actions[s.row]));
            const int rowCount = static_cast<int>(g_page.rows.size());
            const auto option = [&](int row) { return category && row >= 0 && row < rowCount && !g_page.rows[static_cast<size_t>(row)].header; };
            const auto find = [&](T::Kind kind, int row) -> const T *
            {
                for (const T &each : g_targets.list)
                    if (each.kind == kind && each.row == row)
                        return &each;
                return nullptr;
            };
            // The page's cursor to a row; a change waiting on the row left starts now (pageInput no longer sees it move).
            const auto moveCursor = [&](int row)
            {
                if (!option(row) || row == s.pageCursor)
                    return;
                s.pageCursor = row;
                sound(rdram, ctx, runtime, kSeMove);
                leavePending(rdram, ctx, runtime);
            };
            // A slider held: the stop nearest the pointer along its bar (the bar is the value's share of the largest).
            const auto slide = [&](int row)
            {
                const T *bar = find(T::Kind::Slider, row);
                if (!bar || !option(row))
                    return false;
                const options_overlay::PageRow &r = g_page.rows[static_cast<size_t>(row)];
                if (!r.values || r.valueCount <= 0)
                    return false;
                const menu_mouse::Rect span = menu_mouse::fromPicture(rdram, bar->a, 0.0f, bar->b, 0.0f);
                const float f = span.x1 > span.x0 ? std::clamp((h.x - span.x0) / (span.x1 - span.x0), 0.0f, 1.0f) : 0.0f;
                const float want = f * static_cast<float>(std::max(r.values[r.valueCount - 1], 1));
                int best = 0;
                for (int v = 1; v < r.valueCount; ++v)
                    if (std::fabs(static_cast<float>(r.values[v]) - want) < std::fabs(static_cast<float>(r.values[best]) - want))
                        best = v;
                if (pick(g_page, row, best))
                    changedSound(g_page, row, rdram, ctx, runtime);
                return true;
            };
            // The scroll bar held: the scroll whose thumb is nearest the pointer, the cursor kept among the rows shown.
            const auto scroll = [&]()
            {
                const T *track = find(T::Kind::Scroll, -1);
                if (!track || !category)
                    return false;
                const menu_mouse::Rect r = menu_mouse::fromPicture(rdram, 0.0f, track->y0, 0.0f, track->y1);
                const float along = r.y1 > r.y0 ? (h.y - r.y0) / (r.y1 - r.y0) : 0.0f;
                const float thumb = std::clamp(track->a, 0.0f, 1.0f);
                const float tt = thumb < 1.0f ? std::clamp((along - 0.5f * thumb) / (1.0f - thumb), 0.0f, 1.0f) : 0.0f;
                s.pageScroll = options_overlay::pageScrollAt(g_page.page, tt);
                const int shown = options_overlay::pageRowsShown(g_page.page, s.pageScroll);
                if (s.pageCursor < s.pageScroll)
                    moveCursor(nextOption(g_page, s.pageScroll - 1, 1));
                else if (s.pageCursor >= s.pageScroll + shown)
                    moveCursor(nextOption(g_page, s.pageScroll + shown, -1));
                return true;
            };

            // A drag under way follows the pointer until the left button is let go (or a fade starts: input waits).
            if (s.dragRow >= 0 || s.dragScroll)
            {
                if (!h.leftDown || !s.inPage || !category || g_fade.step != FadeStep::Idle ||
                    (s.dragRow >= 0 ? !slide(s.dragRow) : !scroll()))
                    s.dragRow = -1, s.dragScroll = false;
                s.listLit = s.hintLit = -1;
                return;
            }

            // The lights: a list row other than the cursor's, a hint.
            const bool presetAsking = presetsPage && s.inPage && s.presetAsking;
            const bool asking = s.confirmRow >= 0 || presetAsking;
            int listLit = -1, listPointed = -1, hintLit = -1;
            if (t && h.pointing)
            {
                if (t->kind == T::Kind::ListRow && !asking)
                {
                    listPointed = t->row;
                    if (t->row != s.row)
                        listLit = t->row;
                }
                else if (t->kind == T::Kind::Confirm || t->kind == T::Kind::Cancel || t->kind == T::Kind::Prev || t->kind == T::Kind::Next ||
                         t->kind == T::Kind::Reset || t->kind == T::Kind::Back)
                    hintLit = static_cast<int>(t->kind);
            }
            if ((listPointed >= 0 && listPointed != s.listPointed) || (hintLit >= 0 && hintLit != s.hintLit))
                sound(rdram, ctx, runtime, kSeMove);
            s.listLit = listLit;
            s.listPointed = listPointed;
            s.hintLit = hintLit;

            // The hints first (every page has them): their buttons.
            if (t && h.click && (t->kind == T::Kind::Confirm || t->kind == T::Kind::Cancel || t->kind == T::Kind::Reset ||
                                 t->kind == T::Kind::Back))
            {
                if (t->kind == T::Kind::Confirm)
                    pressed |= kOk;
                else if (t->kind == T::Kind::Cancel)
                    pressed |= kCancel;
                else if (t->kind == T::Kind::Back)
                    s.mouseBack = true; // moveHook: out of the screen
                else
                    s.mouseReset = true; // mappingInput / keysInput take it as the reset button
                s.hintLit = -1;
                return;
            }

            // BUTTON MAPPING (the pad's): the labels, then the drum.
            if (s.inMapping && !s.inKeys)
            {
                mapping_page::Edit &e = s.mapEdit;
                const bool readOnly = g_mappingState.readOnly;
                const auto placeOf = [&](int line) {
                    return line >= 0 && line < static_cast<int>(g_mapping.places.size()) ? g_mapping.places[static_cast<size_t>(line)]
                                                                                         : mapping_page::kNone;
                };
                if (t && t->kind == T::Kind::MapLine && !e.drum && !readOnly && placeOf(t->row) != mapping_page::kNone &&
                    (h.moved || h.click) && placeOf(t->row) != s.mapCursor)
                {
                    s.mapCursor = placeOf(t->row);
                    sound(rdram, ctx, runtime, kSeMove);
                }
                if (!t || !h.click)
                    return;
                if (t->kind == T::Kind::MapLine && !e.drum && !readOnly && placeOf(t->row) == s.mapCursor)
                    pressed |= kOk; // its drum opens (a line with nothing to pick: nothing)
                else if (t->kind == T::Kind::Drum && e.drum && g_mapping.view.drumCount > 0)
                {
                    // Turn to the item clicked (the short way round) and pick it.
                    const int count = g_mapping.view.drumCount, now = ((e.target % count) + count) % count;
                    int delta = ((t->index - now) % count + count) % count;
                    if (delta > count / 2)
                        delta -= count;
                    e.target += delta;
                    pressed |= kOk;
                }
                return;
            }
            // The keyboard's page: its rows.
            if (s.inMapping && s.inKeys)
            {
                if (t && t->kind == T::Kind::KeysRow && (h.moved || h.click) && t->row != s.keysCursor &&
                    t->row >= 0 && t->row < static_cast<int>(g_keys.defs.size()))
                {
                    s.keysCursor = t->row;
                    sound(rdram, ctx, runtime, kSeMove);
                }
                if (t && h.click && t->kind == T::Kind::KeysRow && t->row == s.keysCursor)
                    pressed |= kOk; // waits for its key (a fixed row: nothing)
                return;
            }
            // PRESETS: the carousel.
            if (presetsPage && t && (t->kind == T::Kind::PresetYes || t->kind == T::Kind::PresetNo) && presetAsking &&
                (h.moved || h.click) && (t->kind == T::Kind::PresetYes) != s.presetYes)
            {
                s.presetYes = t->kind == T::Kind::PresetYes;
                sound(rdram, ctx, runtime, kSeMove);
            }
            if (presetsPage && t && h.click)
            {
                switch (t->kind)
                {
                case T::Kind::PresetLeft:
                case T::Kind::PresetRight:
                    if (s.inPage && !presetAsking)
                        repeat |= t->kind == T::Kind::PresetLeft ? kLeft : kRight; // a turn, as the d-pad's
                    return;
                case T::Kind::PresetFace:
                    if (!s.inPage && s.confirmRow < 0)
                        enterPage(kind, s, rdram, ctx, runtime); // beside the list: opens it
                    else if (s.inPage && !presetAsking)
                        pressed |= kOk; // uses it (asks first from custom settings)
                    return;
                case T::Kind::PresetYes:
                case T::Kind::PresetNo:
                    if (presetAsking)
                        pressed |= kOk;
                    return;
                default:
                    break;
                }
            }

            const bool pagePart = t && (t->kind == T::Kind::PageRow || t->kind == T::Kind::Choice || t->kind == T::Kind::Left ||
                                        t->kind == T::Kind::Right || t->kind == T::Kind::Slider);
            if (t && h.moved && !h.click)
            {
                // Hover: the open page's cursor (the list's only lights: K, Nov 29), or the Yes / No.
                if (pagePart && s.inPage && !asking)
                    moveCursor(t->row);
                else if ((t->kind == T::Kind::Yes || t->kind == T::Kind::No) && asking && (t->kind == T::Kind::Yes) != s.confirmYes)
                {
                    s.confirmYes = t->kind == T::Kind::Yes;
                    sound(rdram, ctx, runtime, kSeMove);
                }
            }
            if (!t || !h.click)
                return;
            if (asking && t->kind != T::Kind::Yes && t->kind != T::Kind::No)
                return; // a Yes / No asks: only it and the hints, as the keys
            switch (t->kind)
            {
            case T::Kind::ListRow:
                if (t->row < 0 || t->row >= k.rowCount || (t->row == s.row && s.inPage))
                    break; // its page is open already
                if (s.inPage)
                {
                    s.inPage = false;
                    leavePending(rdram, ctx, runtime);
                }
                s.row = t->row;
                s.listLit = -1;
                pressed |= kOk; // OK on it (act): a category opens its page, EXIT asks (again: quits)
                break;
            case T::Kind::PageRow:
                if (!option(t->row))
                    break;
                if (!s.inPage)
                {
                    enterPage(kind, s, rdram, ctx, runtime); // the page beside the list, at the row clicked
                    if (s.inPage)
                        s.pageCursor = t->row;
                }
                else
                {
                    moveCursor(t->row);
                    if (t->row == g_page.mappingRow && g_fade.step == FadeStep::Idle)
                        pressed |= kOk; // BUTTON MAPPING opens; other rows' names pick nothing
                }
                break;
            case T::Kind::Choice:
            case T::Kind::Left:
            case T::Kind::Right:
            case T::Kind::Slider:
                if (!s.inPage || !option(t->row))
                    break;
                moveCursor(t->row);
                if (g_fade.step != FadeStep::Idle)
                    break; // the row left had a change waiting: its fade first, as the keys wait
                if (t->kind == T::Kind::Choice)
                {
                    if (pick(g_page, t->row, t->index))
                        changedSound(g_page, t->row, rdram, ctx, runtime);
                }
                else if (t->kind == T::Kind::Slider)
                {
                    if (slide(t->row))
                        s.dragRow = t->row;
                }
                else if (change(g_page, t->row, t->kind == T::Kind::Left ? -1 : 1, false))
                    changedSound(g_page, t->row, rdram, ctx, runtime);
                break;
            case T::Kind::Scroll:
                if (s.inPage && scroll() && g_fade.step == FadeStep::Idle)
                    s.dragScroll = true;
                break;
            case T::Kind::Yes:
            case T::Kind::No:
                if (!asking)
                    break;
                s.confirmYes = t->kind == T::Kind::Yes;
                pressed |= kOk;
                break;
            case T::Kind::Prev:
            case T::Kind::Next:
                if (!s.inPage)
                    break;
                switchCategory(kind, s, t->kind == T::Kind::Prev ? -1 : 1, rdram, ctx, runtime);
                leavePending(rdram, ctx, runtime);
                break;
            default: // the hints, BUTTON MAPPING's, the keys' and PRESETS' parts: above
                break;
            }
        }
#else
        void optionsMouse(int, Screen &, uint64_t &, uint64_t &, uint8_t *, R5900Context *, PS2Runtime *) {}
#endif

        // Entry 2 (open), wrapped: our list starts at its top.
        template <int N>
        void openHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4);
            g_original[N][0](rdram, ctx, runtime);
            g_screen[N] = Screen{self};
            g_titleSwitch = TitleSwitch{};
            if (!g_iniPath.empty() && !g_ini.load(g_iniPath))
                KM_WARN(Game, "options screen: could not read GHR.ini");
        }

        // Entry 3 (close: releases the layout), wrapped: our text goes with it.
        template <int N>
        void closeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Closed mid-fade (the game's own closing fade takes over): a change not made yet is made now.
            if (g_fade.step == FadeStep::Out)
            {
                if (g_fade.restore)
                    restoreDefaults();
                else if (!g_fade.preset.empty())
                    for (const settings::Setting *setting : g_fade.preset)
                        apply(*setting);
                else if (g_fade.setting)
                    apply(*g_fade.setting);
            }
            g_fade = FadeRun{};
            g_wallStarted = false;
            flushPending(); // the screen closed on a row with a change waiting
            clearOverlay();
            g_screen[N] = Screen{};
            g_original[N][1](rdram, ctx, runtime);
        }

        // Entry 5 (move): the pad.
        template <int N>
        void moveHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4);
            if (mode(self) != 0)
                return g_original[N][3](rdram, ctx, runtime);
            const uint32_t ra = GPR_U32(ctx, 31);
            Screen &s = screenOf(N, self);
            const Kind &k = kKinds[N];
            g_visibleKind = N;
            if (g_fade.step != FadeStep::Idle)
            {
                stepFade(N, rdram, ctx, runtime); // the menu's input waits for the fade
                ctx->pc = ra;
                return;
            }
            uint64_t pressed = rd64(kCommand), repeat = rd64(kCommandRepeat);
            optionsMouse(N, s, pressed, repeat, rdram, ctx, runtime); // before the keys: a click is this move's buttons
            if (g_voiceDueMs)
            {
                // Still held on the d-pad (the keyboard's arrows drive it too): wait on. The stick has no held word here,
                // so its steps (the menu repeats every few frames) keep pushing the time out instead.
                const auto gameBit = [](uint16_t iop) { return static_cast<uint16_t>((iop >> 8) | (iop << 8)); };
                uint16_t held = 0;
                std::memcpy(&held, at(game::GameWork::address(game::GameWork::kPadHeld)), sizeof(held));
                if (held & (gameBit(ps2x::iop::PadButton::Left) | gameBit(ps2x::iop::PadButton::Right)))
                    g_voiceDueMs = std::max(g_voiceDueMs, nowMsSteady() + 100);
            }
            if (g_voiceDueMs && nowMsSteady() >= g_voiceDueMs)
            {
                g_voiceDueMs = 0;
                previewSound(rdram, ctx, runtime, kSePickupLine); // the Voices slider settled
            }
            if (std::exchange(s.mouseBack, false))
            {
                // "< BACK" (K, Nov 29): out to the screen before (the title or the pause menu) from wherever the cursor
                // is, as Cancel on the list does; a question asking is dropped (a change waiting applies on the close).
                s.inPage = s.inMapping = s.inKeys = s.presetAsking = s.quitArmed = false;
                s.mapEdit.drum = false;
                s.confirmRow = -1;
                sound(rdram, ctx, runtime, kSeBack);
                wr32(self + kResult, static_cast<uint32_t>(kResultBack));
                ctx->pc = ra;
                return;
            }
            if (s.quitArmed)
            {
                // EXIT asked: a second confirm quits, Cancel only takes the question back, any other press moves on.
                if ((pressed & kOk) && !(pressed & kCancel) && k.actions[s.row] == Action::Exit)
                {
                    quitGame(runtime);
                    ctx->pc = ra;
                    return;
                }
                if (pressed & kCancel)
                {
                    sound(rdram, ctx, runtime, kSeBack);
                    s.quitArmed = false;
                    ctx->pc = ra;
                    return;
                }
                if (pressed || (repeat & (kUp | kDown)))
                    s.quitArmed = false;
            }
            if ((pressed & (kOk | kStart)) == kStart)
            {
                sound(rdram, ctx, runtime, kSeBack);
                wr32(self + kResult, static_cast<uint32_t>(kResultClose));
            }
            else if (s.confirmRow >= 0)
                confirm(N, s, pressed, repeat, rdram, ctx, runtime);
            else if (s.inPage && s.inMapping && mappingDeviceChanged(s))
                swapMappingPage(s); // the device in use picks the page (K, Nov 16): swapped at once, that press dropped
            else if (s.inPage && s.inMapping && s.inKeys)
                keysInput(s, pressed, repeat, rdram, ctx, runtime);
            else if (s.inPage && s.inMapping)
                mappingInput(s, pressed, repeat, rdram, ctx, runtime);
            else if (s.inPage)
                pageInput(N, s, pressed, repeat, rdram, ctx, runtime);
            else if (pressed & kOk)
                act(N, s, rdram, ctx, runtime);
            else if ((pressed & kCancel) != 0u)
            {
                sound(rdram, ctx, runtime, kSeBack);
                wr32(self + kResult, static_cast<uint32_t>(kResultBack));
            }
            else if ((pressed & kRight) && splitView() && isPage(k.actions[s.row]))
                enterPage(N, s, rdram, ctx, runtime); // the page beside the list (K, Nov 14)
            else if ((repeat & (kUp | kDown)) && k.rowCount > 1)
            {
                // Round from the last row to the first and back (K, Nov 14).
                s.row = (s.row + ((repeat & kUp) ? k.rowCount - 1 : 1)) % k.rowCount;
                sound(rdram, ctx, runtime, kSeMove);
            }
            ctx->pc = ra;
        }

        // Entry 4 (update): what is shown, then the layouts move (as the game's does at its end).
        template <int N>
        void updateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4);
            const Kind &k = kKinds[N];
            patchWall(N, self);
            if (mode(self) != 0)
            {
                g_original[N][2](rdram, ctx, runtime);
                // The game's own modes over our wall: its row names and values (and the cursor) would float on it.
                for (int id = 0; id <= k.hideUpTo; ++id)
                    setHidden(idEntry(self, id), true);
                return;
            }
            const uint32_t ra = GPR_U32(ctx, 31);
            Screen &s = screenOf(N, self);
            if (s.backdrop == 0u)
                s.backdrop = findBackdrop(self);
            for (int id = 0; id < k.ids; ++id) // the game draws only the backdrop
                setHidden(idEntry(self, id), true);
            callGuest(rdram, ctx, runtime, kIdMove, {self + k.page});
            callGuest(rdram, ctx, runtime, kIdMove, {self});
            ctx->pc = ra;
        }

        // Entry 6 (draw): the backdrop, and our list for the overlay.
        template <int N>
        void drawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4);
            if (mode(self) != 0)
            {
                clearOverlay();
                return g_original[N][4](rdram, ctx, runtime);
            }
            const uint32_t ra = GPR_U32(ctx, 31);
            Screen &s = screenOf(N, self);
            if (s.backdrop == 0u)
                s.backdrop = findBackdrop(self);
            hud::claimOwnScreen();
            callGuest(rdram, ctx, runtime, kIdTrans, {self});
            const float backdrop = valid(s.backdrop, ent::kSize) ? static_cast<float>(*at(s.backdrop + kEntColour + 3u)) / 128.0f : 1.0f;
            sendOverlay(N, s, std::min(backdrop, 1.0f) * screenFade());
            ctx->pc = ra;
        }

        bool hook(PS2Runtime &runtime, uint32_t address, const char *name, GuestFunction implementation, GuestFunction &original)
        {
            if (!runtime.hasFunction(address) || !(original = runtime.lookupFunction(address)))
                return false;
            return FunctionHooks::instance().replace(address, name, implementation, ReplacementStatus::Native, "the OPTIONS screen of God Hand: Rearmed");
        }

        // ---- the pause menu (cSubScrMenu, vtable 0x41F6C8; claude/subscreen-vtables.md) -------------------------------
        // K, Nov 26: its EXIT ("Return to game") quits the game after a second confirm, and it shows the OPTIONS
        // screen's confirm / cancel hints. Its move (0x165EB8): cursor +0x5A (rows 0..4: techniques, roulette, map,
        // options, EXIT), OK (pressed bit 28, only while +0x2A2 bit 0 is clear) sets +0x60 to 1..4 or -1 (EXIT: close),
        // Cancel / Start (bits 29 / 21) -1. Its update (0x165638) gives the help line's two text entries (+0xC0 / +0xC4,
        // message id at +0x90) message 0x2000 + the cursor, from the menu's own bank (bank 2, idsubscrmenu_us.idd:
        // entry 4 "Return to game"). Ours: message 0x2004 pointed at "Quit game", and while asking, the entries given
        // message 0x3043 (a free "<7d>" placeholder of bank 3; style_presets.cpp) pointed at the question. The texts
        // sit in guest scratch below the ELF at 0xFFD20 / 0xFFD40 (tutorial_text.cpp keeps the map).
        constexpr uint32_t kPauseOpen = 0x00164F30u, kPauseClose = 0x001655D8u, kPauseUpdate = 0x00165638u,
                           kPauseMove = 0x00165EB8u, kPauseDraw = 0x00165E88u;
        constexpr uint32_t kPauseCursor = 0x5Au, kPauseOkLock = 0x2A2u, kPauseHelpA = 0xC0u, kPauseHelpB = 0xC4u,
                           kTextMessage = 0x90u;
        constexpr int kPauseExitRow = 4;
        constexpr uint16_t kQuitMessage = 0x2004u, kChickenMessage = 0x3043u;
        constexpr uint32_t kQuitText = 0x000FFD20u, kChickenText = 0x000FFD40u; // 0x20 / 0x80 bytes
        constexpr uint32_t kMessageManager = 0x003C23A4u; // cMessage: 16 bank pointers; id >> 12 picks the bank
        GuestFunction g_pauseOriginal[5] = {};
        bool g_pauseArmed = false;
        bool g_pauseMoved = false; // its move ran since the last draw (it is the screen up)
        bool g_pauseShown = false; // our hints are on the screen
        // The hints as clickable (K, Nov 28: Exit is Quit game now, so the mouse had no way back but a right click):
        // where the last list put them (their drawn places: GSPcsx2Backend::ScreenItemRect), the one the mouse points
        // at (drawn lit: 0 confirm, 1 cancel, -1 none).
        options_overlay::HintItems g_pauseHintItems;
        int g_pauseHintLit = -1;

        // The menu font's codes (claude/tutorial-text.md; '?' 0x22 read from the game's own "...like to reset?").
        uint16_t menuGlyph(char c)
        {
            if (c >= 'A' && c <= 'Z')
                return static_cast<uint16_t>(0x40 + (c - 'A'));
            if (c >= 'a' && c <= 'z')
                return static_cast<uint16_t>(0x5A + (c - 'a'));
            if (c >= '0' && c <= '9')
                return static_cast<uint16_t>(0x36 + (c - '0'));
            switch (c)
            {
            case '.': return 0x21u;
            case '!': return 0x23u;
            case '?': return 0x22u;
            case ',': return 0x7Eu;
            case '\'': return 0x27u;
            case '\n': return 0xA001u;
            default: return 0x35u;
            }
        }
        void writeMenuText(uint32_t address, const char *text, uint32_t bytes)
        {
            uint32_t at_ = address;
            for (const char *c = text; *c && at_ + 4u <= address + bytes; ++c, at_ += 2u)
            {
                const uint16_t g = menuGlyph(*c);
                std::memcpy(at(at_), &g, 2);
            }
            const uint16_t end = 0x8001u;
            std::memcpy(at(at_), &end, 2);
        }
        // A message's entry pointed at our text (an offset from its bank, wrapping below it).
        bool pointMenuMessage(uint16_t id, uint32_t text)
        {
            const uint32_t mgr = rd32(kMessageManager) & PS2_RAM_MASK;
            if (!valid(mgr, 64u))
                return false;
            const uint32_t bank = rd32(mgr + 4u * (id >> 12)) & PS2_RAM_MASK;
            if (!valid(bank, 8u) || (id & 0xFFFu) >= rd32(bank) || !valid(bank + 8u * (id & 0xFFFu) + 8u))
                return false;
            const uint32_t word = bank + 8u * (id & 0xFFFu) + 4u;
            if (rd32(word) != text - bank)
                wr32(word, text - bank);
            return true;
        }

        void pauseOpenHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_pauseArmed = false;
            g_pauseHintItems = {}; // until this opening's hints are drawn
            g_pauseHintLit = -1;
            g_pauseOriginal[0](rdram, ctx, runtime);
        }

        void pauseCloseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_pauseArmed = false;
            g_pauseMoved = false;
            if (g_pauseShown)
            {
                clearOverlay();
                g_pauseShown = false;
            }
            g_pauseOriginal[1](rdram, ctx, runtime);
        }

        // The pause menu's mouse (menu_mouse.h; K, Nov 28). Its five rows are its five labels, entries +0x80..+0x90 (one
        // per row, the update 0x165638 shows only the cursor's; read from a save state with the menu open, Nov 28:
        // 125-130 x 32-35 centred at y 50 / 101 / 153 / 204 / 257), and the cursor's marker +0x94 (24 x 64, right of
        // them). Each row: its label's drawn extent (menu_mouse::drawn, relative to its draw position; until that label
        // has been drawn, the extent of one that has) at its draw position; x the union of the five and the marker (the
        // widest once each label has been the cursor's: K's log, Nov 28, x0 21..46 by the label); y in bands halfway to
        // the next row. Hovering a
        // row moves the cursor there with the move sound the game's own up / down plays (0x15F, func_002CB8A0 in the
        // move 0x165EB8).
        constexpr uint32_t kPauseLabels = 0x80u, kPauseMarker = 0x94u;

        // The status panel's L1 / R1 (K, Nov 29: clickable): painted on the menu's backdrop beside the dial, not entries
        // of their own. The pause root's layout (idsubscrmenu_us.idd, its first IDP) is the screen's own cIDBase (self:
        // entries *(+4), count +0xC = 36, record order; K's quick.previous.state of Nov 24: labels = entries 14-18, the
        // dial entry 25 id 0x15 at (456, 323)); the cIDBases at +0x100 / +0x180 / +0x230 (18 / 19 / 9 entries, moved by
        // func_001661A0) are other parts. The one holding the labels (+0x80) is searched, self's first. Its dial lamps (record 25,
        // id 0x15, 41 x 42 at (456, 323)) sit between the badges; the backdrop (record 20, 512 x 450 at (255, 224), uv
        // 0..512 x 0.5..450.6 of the 512 x 512 sheet) puts the sheet's pixel (u, v) at (u - 1, v - 1.5), so the badges
        // (sheet pixels L1 x 409..431, R1 480..502, y 314..334; glyphs 413..426 / 485..497 x 319..330) are at the dial's
        // place + (-48..-26 / +23..+45, -10.5..+9.5). The move 0x165EB8 takes R1 / L1 on the repeat word (bits 40 / 36,
        // 0x165FA4 / 0x16600C: the Olivia picture +0x2A0 +1 / -1, sound 0x164) unless +0x2A2 bit 1 is set.
        // First built from the backdrop's drawn extent and record order (K, Nov 29: the badges took no click): now the
        // dial found by its id, its draw position (+0x50 / +0x54) the anchor; a miss is logged once.
        constexpr int kPauseDialId = 0x15;
        constexpr float kBadgeY0 = -10.5f, kBadgeY1 = 9.5f, kBadgeX[2][2] = {{-48.0f, -26.0f}, {23.0f, 45.0f}};
        constexpr uint64_t kCmdL1 = 1ull << 36, kCmdR1 = 1ull << 40;
        bool g_pauseDialWarned = false;

        // The dial's entry, from the cIDBase holding the labels (0: not found).
        uint32_t pauseDial(uint32_t self, uint32_t label0)
        {
            for (const uint32_t base : {0x0u, 0x100u, 0x180u, 0x230u})
            {
                const uint32_t entries = rd32(self + base + 4u) & PS2_RAM_MASK;
                const int32_t count = static_cast<int32_t>(rd32(self + base + 0xCu));
                if (count <= 0 || count > 512 || !valid(entries, 0xACu * static_cast<uint32_t>(count)) || label0 < entries ||
                    label0 >= entries + 0xACu * static_cast<uint32_t>(count))
                    continue;
                for (int32_t i = 0; i < count; ++i)
                {
                    const uint32_t e = entries + 0xACu * static_cast<uint32_t>(i);
                    if ((rd32(e + 0x2Cu) & 0x80000000u) != 0u && *at(e + 0x2Au) == kPauseDialId)
                        return e;
                }
                if (!g_pauseDialWarned)
                    KM_WARN(Input, "pause mouse: no dial (id 0x15) among the labels' layout's " << count << " entries (+0x" << std::hex
                                                                                               << base << "): L1 / R1 not clickable");
                g_pauseDialWarned = true;
                return 0u;
            }
            if (!g_pauseDialWarned)
                KM_WARN(Input, "pause mouse: the labels' layout is none of self / +0x100 / +0x180 / +0x230: L1 / R1 not clickable");
            g_pauseDialWarned = true;
            return 0u;
        }

        void pauseMouse(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t self)
        {
            uint32_t entries[6];
            for (int i = 0; i < 6; ++i)
            {
                entries[i] = rd32(self + kPauseLabels + 4u * static_cast<uint32_t>(i)) & PS2_RAM_MASK; // the 6th: +0x94
                if (!valid(entries[i], 0x60u))
                    return;
            }
            static_assert(kPauseLabels + 4u * 5u == kPauseMarker, "the marker follows the five labels");
            menu_mouse::watch(entries, 6);
            const int8_t cursor = static_cast<int8_t>(*at(self + kPauseCursor));
            menu_mouse::Rect label;
            bool haveLabel = cursor >= 0 && cursor < 5 && menu_mouse::drawn(entries[cursor], label);
            for (int i = 0; i < 5 && !haveLabel; ++i)
                haveLabel = menu_mouse::drawn(entries[i], label);
            std::array<menu_mouse::Rect, 5> rows{};
            int count = 0;
            if (haveLabel)
            {
                const auto pos = [&](uint32_t entry, uint32_t offset)
                {
                    float v;
                    const uint32_t bits = rd32(entry + offset);
                    std::memcpy(&v, &bits, sizeof(v));
                    return v;
                };
                float centre[5], x0 = 1e9f, x1 = -1e9f;
                bool ordered = true;
                for (int i = 0; i < 5; ++i)
                {
                    const float dx = pos(entries[i], 0x50u), dy = pos(entries[i], 0x54u); // IDBaseEnt kDrawX / kDrawY
                    menu_mouse::Rect own;
                    const menu_mouse::Rect &r = menu_mouse::drawn(entries[i], own) ? own : label;
                    x0 = std::fmin(x0, dx + r.x0);
                    x1 = std::fmax(x1, dx + r.x1);
                    centre[i] = dy + 0.5f * (r.y0 + r.y1);
                    ordered = ordered && std::isfinite(centre[i]) && (i == 0 || centre[i] > centre[i - 1] + 4.0f);
                }
                menu_mouse::Rect marker;
                if (menu_mouse::drawn(entries[5], marker))
                {
                    const float mx = pos(entries[5], 0x50u);
                    x0 = std::fmin(x0, mx + marker.x0);
                    x1 = std::fmax(x1, mx + marker.x1);
                }
                if (ordered && x1 > x0)
                {
                    for (int i = 0; i < 5; ++i)
                    {
                        const float up = i > 0 ? 0.5f * (centre[i] - centre[i - 1]) : 0.5f * (centre[1] - centre[0]);
                        const float down = i < 4 ? 0.5f * (centre[i + 1] - centre[i]) : 0.5f * (centre[4] - centre[3]);
                        rows[static_cast<size_t>(i)] = menu_mouse::Rect{x0, centre[i] - up, x1, centre[i] + down};
                    }
                    count = 5;
                }
            }
            // Confirm and Cancel in the corner, the status panel's L1 / R1: click items (their click is the button,
            // given to this move).
            std::array<menu_mouse::Rect, 9> items{};
            bool clicks[9] = {};
            int hintOf[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
            for (int i = 0; i < count; ++i)
                items[static_cast<size_t>(i)] = rows[static_cast<size_t>(i)];
            int n = count;
            for (int which = 0; which < 2; ++which)
            {
                const int first = g_pauseHintItems.first[which], last = g_pauseHintItems.last[which];
                float box[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                bool any = false;
                for (int i = first; first >= 0 && i <= last; ++i)
                {
                    float r[4];
                    if (!GSPcsx2Backend::ScreenItemRect(static_cast<uint32_t>(i), r))
                        continue;
                    box[0] = std::fmin(box[0], r[0]), box[1] = std::fmin(box[1], r[1]);
                    box[2] = std::fmax(box[2], r[2]), box[3] = std::fmax(box[3], r[3]);
                    any = true;
                }
                menu_mouse::Rect game;
                if (any && menu_mouse::fromWindow(rdram, box, game))
                {
                    items[static_cast<size_t>(n)] = game;
                    clicks[n] = true;
                    hintOf[n] = which;
                    ++n;
                }
            }
            if (const uint32_t dial = pauseDial(self, entries[0]))
            {
                float dx, dy;
                const uint32_t bx = rd32(dial + 0x50u), by = rd32(dial + 0x54u); // IDBaseEnt kDrawX / kDrawY
                std::memcpy(&dx, &bx, sizeof(dx));
                std::memcpy(&dy, &by, sizeof(dy));
                if (!g_pauseDialWarned && std::isfinite(dx) && std::isfinite(dy))
                {
                    KM_INFO(Input, "pause mouse: L1 / R1 beside the dial at (" << dx << ", " << dy << ")");
                    g_pauseDialWarned = true; // once a run
                }
                if (std::isfinite(dx) && std::isfinite(dy))
                    for (int side = 0; side < 2; ++side)
                    {
                        items[static_cast<size_t>(n)] = {dx + kBadgeX[side][0], dy + kBadgeY0, dx + kBadgeX[side][1], dy + kBadgeY1};
                        clicks[n] = true;
                        hintOf[n] = 2 + side; // 2 L1, 3 R1 (no light of ours: the game's art)
                        ++n;
                    }
            }
            const menu_mouse::Hover hover = menu_mouse::hover(rdram, items.data(), n, clicks);
            const int pointed = hover.item >= 0 && hover.pointing ? hintOf[hover.item] : -1;
            if (pointed >= 0 && pointed != g_pauseHintLit)
                sound(rdram, ctx, runtime, kSeMove);
            g_pauseHintLit = pointed;
            if (hover.item >= 0 && hintOf[hover.item] >= 0)
            {
                if (hover.click && hintOf[hover.item] >= 2)
                {
                    // L1 / R1 on the repeat word, as the shoulder's press (the move reads them there).
                    uint64_t rep = rd64(kCommand + 0x10u);
                    rep = (rep & ~(kCmdL1 | kCmdR1)) | (hintOf[hover.item] == 2 ? kCmdL1 : kCmdR1);
                    std::memcpy(at(kCommand + 0x10u), &rep, sizeof(rep));
                }
                else if (hover.click)
                {
                    const uint64_t press = hintOf[hover.item] == 0 ? kOk : kCancel, none = 0u;
                    std::memcpy(at(kCommand), &press, sizeof(press)); // that button alone, this move
                    std::memcpy(at(kCommand + 0x10u), &none, sizeof(none)); // and no repeat (GameWork +0x1B0)
                    g_pauseHintLit = -1;
                }
                return;
            }
            if (hover.take && hover.item != cursor)
            {
                *at(self + kPauseCursor) = static_cast<uint8_t>(hover.item);
                sound(rdram, ctx, runtime, kSeMove);
            }
        }

        void pauseMoveHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!valid(self, 0x2A4u))
                return g_pauseOriginal[3](rdram, ctx, runtime);
            g_pauseMoved = true;
            pauseMouse(rdram, ctx, runtime, self); // before the move reads the cursor: a click confirms the row under it
            const uint32_t ra = GPR_U32(ctx, 31);
            const uint64_t pressed = rd64(kCommand);
            const int8_t cursor = static_cast<int8_t>(*at(self + kPauseCursor));
            if (cursor == kPauseExitRow && (*at(self + kPauseOkLock) & 1u) == 0u && !caseRun())
            {
                if ((pressed & kOk) && !(pressed & kCancel))
                {
                    if (g_pauseArmed)
                        quitGame(runtime);
                    else
                    {
                        sound(rdram, ctx, runtime, kSeOk);
                        g_pauseArmed = true;
                    }
                    ctx->pc = ra;
                    return;
                }
                if (g_pauseArmed && (pressed & kCancel))
                {
                    sound(rdram, ctx, runtime, kSeBack); // the question taken back; the menu stays
                    g_pauseArmed = false;
                    ctx->pc = ra;
                    return;
                }
            }
            const uint32_t result = rd32(self + kResult);
            g_pauseOriginal[3](rdram, ctx, runtime);
            if (static_cast<int8_t>(*at(self + kPauseCursor)) != kPauseExitRow || pressed)
                g_pauseArmed = false;
            if (rd32(self + kResult) != result && g_pauseShown)
            {
                clearOverlay(); // leaving for another screen (its own overlay, if any, follows) or closing
                g_pauseShown = false;
            }
        }

        void pauseUpdateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            g_pauseOriginal[2](rdram, ctx, runtime);
            if (!valid(self, 0x2A4u) || static_cast<int8_t>(*at(self + kPauseCursor)) != kPauseExitRow || caseRun())
                return;
            writeMenuText(kQuitText, "Quit game", 0x20u);
            pointMenuMessage(kQuitMessage, kQuitText);
            if (!g_pauseArmed)
                return;
            writeMenuText(kChickenText, kQuitQuestion, 0x80u);
            if (!pointMenuMessage(kChickenMessage, kChickenText))
                return;
            for (const uint32_t slot : {kPauseHelpA, kPauseHelpB})
            {
                const uint32_t entry = rd32(self + slot) & PS2_RAM_MASK;
                if (valid(entry, kTextMessage + 2u))
                    std::memcpy(at(entry + kTextMessage), &kChickenMessage, 2);
            }
        }

        void pauseDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_pauseOriginal[4](rdram, ctx, runtime);
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
            if (!g_pauseMoved)
            {
                if (g_pauseShown)
                {
                    clearOverlay();
                    g_pauseShown = false;
                    g_pauseHintItems = {};
                }
                return;
            }
            g_pauseMoved = false;
            const HintArt &hints = hintArt();
            options_overlay::Hint confirm, cancel;
            confirm.art[0] = hints.confirm[0].c_str();
            confirm.art[1] = hints.confirm[1].c_str();
            confirm.word = "Confirm";
            confirm.lit = g_pauseHintLit == 0;
            cancel.art[0] = hints.cancel.c_str();
            cancel.word = "Cancel";
            cancel.lit = g_pauseHintLit == 1;
            options_overlay::buildHints(g_aspect, screenFade(), confirm, cancel, g_items, g_strings, &g_pauseHintItems);
            GSPcsx2Backend::SetScreen(g_items.data(), static_cast<uint32_t>(g_items.size()), g_strings.data(),
                                      static_cast<uint32_t>(g_strings.size()));
            g_pauseShown = true;
            g_lineHintsShown = false;
#endif
        }

        template <int N>
        bool hookKind(PS2Runtime &runtime)
        {
            const Kind &k = kKinds[N];
            GuestFunction *o = g_original[N];
            const bool pause = N == kPause;
            return hook(runtime, k.open, pause ? "cSubScrOption open (options screen)" : "cSubScrOptionT open (options screen)", &openHook<N>, o[0]) &&
                   hook(runtime, k.close, pause ? "cSubScrOption close (options screen)" : "cSubScrOptionT close (options screen)", &closeHook<N>, o[1]) &&
                   hook(runtime, k.update, pause ? "cSubScrOption update (options screen)" : "cSubScrOptionT update (options screen)", &updateHook<N>, o[2]) &&
                   hook(runtime, k.move, pause ? "cSubScrOption move (options screen)" : "cSubScrOptionT move (options screen)", &moveHook<N>, o[3]) &&
                   hook(runtime, k.draw, pause ? "cSubScrOption draw (options screen)" : "cSubScrOptionT draw (options screen)", &drawHook<N>, o[4]);
        }
    }

    void install(PS2Runtime &runtime, const std::filesystem::path &exeDir)
    {
        g_ram = runtime.memory().getRDRAM();
        g_aspect = std::clamp(aspectRatio(), 1.0f, 4.0f);
        g_iniPath = exeDir / "GHR.ini";
        if (g_ini.load(g_iniPath))
            readGameOptions(); // the game's own options and the volumes, from the start
        // The functions are hooked first: a half-hooked screen would mix the game's and ours.
        for (int kind = 0; kind < 2; ++kind)
            for (const uint32_t address : {kKinds[kind].open, kKinds[kind].close, kKinds[kind].update, kKinds[kind].move, kKinds[kind].draw})
                if (!runtime.hasFunction(address))
                {
                    KM_WARN(Game, "options screen: 0x" << std::hex << address << std::dec << " is not hookable; the game's own Options screens stay");
                    return;
                }
        if (!hookKind<kPause>(runtime) || !hookKind<kTitle>(runtime))
        {
            KM_WARN(Game, "options screen: hooking failed; the Options screens may be the game's");
            return;
        }
        // The pause menu: EXIT -> Quit game, the confirm / cancel hints (K, Nov 26).
        if (!hook(runtime, kPauseOpen, "cSubScrMenu open (pause menu hints / Quit)", &pauseOpenHook, g_pauseOriginal[0]) ||
            !hook(runtime, kPauseClose, "cSubScrMenu close (pause menu hints / Quit)", &pauseCloseHook, g_pauseOriginal[1]) ||
            !hook(runtime, kPauseUpdate, "cSubScrMenu update (pause menu Quit text)", &pauseUpdateHook, g_pauseOriginal[2]) ||
            !hook(runtime, kPauseMove, "cSubScrMenu move (pause menu Quit)", &pauseMoveHook, g_pauseOriginal[3]) ||
            !hook(runtime, kPauseDraw, "cSubScrMenu draw (pause menu hints)", &pauseDrawHook, g_pauseOriginal[4]))
            KM_WARN(Game, "options screen: the pause menu is not hookable; its EXIT returns to the game as before");
        const auto utf8 = [](const fs::path &path)
        {
            const std::u8string text = path.u8string();
            return std::string(reinterpret_cast<const char *>(text.data()), text.size());
        };
        options_overlay::setAssets(utf8(kamite::paths::resources() / "fonts" / "ArchivoNarrow-SemiBold.ttf"),
                                   utf8(kamite::paths::resources() / "fonts" / "DejaVuSans-Bold.ttf"),
                                   utf8(kamite::paths::resources() / "options"));
        options_overlay::setScrollBar(utf8(kamite::paths::resources() / "options" / "scroll_track.png"),
                                      utf8(kamite::paths::resources() / "options" / "scroll_thumb.png"));
        options_overlay::setSliderFill(utf8(kamite::paths::resources() / "options" / "slider_fill.png"));
        // The titles' letters (their glow left out): where the L1 / R1 hints go beside them.
        for (const char *name : {"presets", "controls", "display", "graphics", "interface", "gameplay", "sound"})
        {
            const std::string path = utf8(kamite::paths::resources() / "options" / (std::string("title_") + name + ".png"));
            ::Image title = LoadImage(path.c_str());
            if (title.data)
            {
                const Rectangle letters = GetImageAlphaBorder(title, 0.5f);
                if (letters.width > 0.0f)
                    options_overlay::setTitleLetters(name, letters.x, letters.x + letters.width);
                UnloadImage(title);
            }
        }
        g_exeDir = exeDir;
        preparePresetPhotos(exeDir); // the disc's photos once into cache/presets (milliseconds; before the game runs)
        ps2_host_display::setModeListener(&onWindowMode);
        ps2_host_display::setFpsCounterListener([](bool on) { g_fpsCounterKey.store(on ? 1 : 0, std::memory_order_relaxed); });
        std::thread(prepare, exeDir, g_aspect, g_wallGeneration.load(), 0).detach();
        KM_INFO(Game, "options screen: the title and pause Options open the God Hand: Rearmed screen (aspect " << g_aspect << ")");
    }

    bool showLineHints(const options_overlay::LineHint *hints, int count, float width2d, std::vector<std::pair<int, int>> &where)
    {
        where.assign(static_cast<size_t>(std::max(count, 0)), {-1, -1});
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
        float rect[4];
        if (g_pauseShown || !GSPcsx2Backend::PresentRect(rect) || rect[2] - rect[0] < 1.0f || rect[3] - rect[1] < 1.0f)
            return false;
        options_overlay::buildLineHints((rect[2] - rect[0]) / (rect[3] - rect[1]), screenFade(), width2d, hints, count, g_items,
                                        g_strings, &where);
        GSPcsx2Backend::SetScreen(g_items.data(), static_cast<uint32_t>(g_items.size()), g_strings.data(),
                                  static_cast<uint32_t>(g_strings.size()));
        g_lineHintsShown = true;
        g_lineHintsFrame = g_frameCount;
        return true;
#else
        (void)hints, (void)width2d;
        return false;
#endif
    }

    bool showCornerHint(const char *word, bool lit, std::pair<int, int> &where)
    {
        where = {-1, -1};
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
        float rect[4];
        if (g_pauseShown || !GSPcsx2Backend::PresentRect(rect) || rect[2] - rect[0] < 1.0f || rect[3] - rect[1] < 1.0f)
            return false;
        const HintArt &art = hintArt();
        options_overlay::Hint confirm, none;
        confirm.art[0] = art.confirm[0].c_str();
        confirm.art[1] = art.confirm[1].c_str();
        confirm.word = word;
        confirm.lit = lit;
        options_overlay::HintItems items;
        options_overlay::buildHints((rect[2] - rect[0]) / (rect[3] - rect[1]), screenFade(), confirm, none, g_items, g_strings, &items);
        GSPcsx2Backend::SetScreen(g_items.data(), static_cast<uint32_t>(g_items.size()), g_strings.data(),
                                  static_cast<uint32_t>(g_strings.size()));
        where = {items.first[0], items.last[0]};
        g_lineHintsShown = true;
        g_lineHintsFrame = g_frameCount;
        return true;
#else
        (void)word, (void)lit;
        return false;
#endif
    }

    void onFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_ram)
            return;
        ++g_frameCount;
#if defined(KAMITE_HAS_SCREEN_OVERLAY)
        if (g_lineHintsShown && g_frameCount - g_lineHintsFrame >= 2u)
        {
            clearOverlay(); // the screen that sent them has gone
            g_lineHintsShown = false;
        }
#endif
        pickupRecordBack(); // the voice preview's line back to the game's pickup sound
        if (ps2x::hotkeys::take(ps2x::hotkeys::Action::ToggleTextures))
        {
            // T: kept as the Replacement Textures option, as if its row had changed (K, Nov 22).
            if (!g_iniPath.empty())
                g_ini.load(g_iniPath);
            const bool on = !hd_textures::packOn();
            g_ini.setBool("Runtime", "PS2X_PCSX2_TEXTURES", on);
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
            hd_textures::setPackOn(on);
        }
        if (ps2x::hotkeys::take(ps2x::hotkeys::Action::ReloadTextures))
            hd_textures::reload();
        // A graphics API switch that ended outside the screen's fade (the screen closed with it waiting).
        if (g_apiWatch && !GSPcsx2Backend::GraphicsApiBusy())
            graphicsApiSwitched();
        if (const int counter = g_fpsCounterKey.exchange(-1, std::memory_order_relaxed); counter >= 0)
        {
            // F3: kept as the FPS Counter option, as if its row had changed.
            if (!g_iniPath.empty())
                g_ini.load(g_iniPath);
            g_ini.setBool("Video", "FpsCounter", counter != 0);
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
        }
        if (const int mode = g_windowMode.exchange(-1, std::memory_order_relaxed); mode >= 0)
        {
            // F11: kept as the Display Mode (K, Nov 13), as if the row had changed.
            if (!g_iniPath.empty())
                g_ini.load(g_iniPath);
            settings::writeDisplayMode(g_ini, mode == 2 ? "fullscreen" : mode == 1 ? "maximized" : "window");
            if (!g_ini.save())
                KM_WARN(Game, "options screen: could not write GHR.ini");
            if (const settings::Setting *s = settings::find("DisplayMode"))
                syncEnv(*s);
        }
        const uint32_t save = rd32(kCoreSavePtr);
        if (save == 0u || !valid(save, kSaveStateBits + 2u))
            return; // not set up yet (the sound mode's setter needs the game's sound running)
        uint16_t bits = 0;
        std::memcpy(&bits, at(save + kSaveStateBits), sizeof(bits));
        const uint16_t gauge = g_lifeGauge ? static_cast<uint16_t>(bits & ~1u) : static_cast<uint16_t>(bits | 1u);
        if (gauge != bits)
            std::memcpy(at(save + kSaveStateBits), &gauge, sizeof(gauge));
        const uint32_t mode = static_cast<uint32_t>(g_soundModeWanted.load());
        if (rd32(save + kSaveSoundMode) != mode)
            wr32(save + kSaveSoundMode, mode);
        if (rd32(kSoundMode) != mode)
            callGuest(rdram, ctx, runtime, kSetSoundMode, {mode});
        const uint8_t vibration = g_vibration ? 1u : 0u;
        if (*at(kVibration) != vibration)
            *at(kVibration) = vibration;
        if (g_reapplyVolumes.exchange(false))
            reapplyStreamVolumes(rdram, ctx, runtime);
    }
}
