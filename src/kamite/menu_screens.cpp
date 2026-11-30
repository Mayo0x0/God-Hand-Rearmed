// Mouse in the game's sub screens beyond the pause menu (menu_screens.h; K, Nov 28; claude/menu-mouse.md "Screens").
#include "kamite/menu_screens.h"

#include "kamite/buck_breaker.h"
#include "kamite/function_hooks.h"
#include "kamite/game_layout.h"
#include "kamite/log.h"
#include "kamite/button_prompts.h"
#include "kamite/menu_mouse.h"
#include "ps2_host_input.h"
#include "kamite/options_overlay.h"
#include "kamite/options_screen.h"
#include "kamite/style_presets.h"
#include "kamite/test_mode.h"
#include "kamite/hud_layout.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_memory.h" // PS2_RAM_MASK
#include "runtime/ps2_time_control.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace kamite::menu_screens
{
    namespace
    {
        namespace ent = game::IDBaseEnt;
        namespace idb = game::IDBase;
        constexpr uint32_t kSePlay = 0x2CB8A0u;  // (0x5FEE00, 0, id, -1, -1, 0, 0): the menus' sound calls
        constexpr uint32_t kSeManager = 0x5FEE00u;
        constexpr uint16_t kSeMove = 0x15Fu;     // what the screens' own up / down / left / right play

        uint8_t *g_ram = nullptr;
        uint8_t *at(uint32_t a) { return g_ram + (a & PS2_RAM_MASK); }
        uint32_t rd32(uint32_t a)
        {
            uint32_t v;
            std::memcpy(&v, at(a), 4);
            return v;
        }
        float rdf(uint32_t a)
        {
            float v;
            std::memcpy(&v, at(a), 4);
            return v;
        }
        bool valid(uint32_t a, uint32_t bytes = 4u) { return a >= 0x100000u && a + bytes <= PS2_RDRAM_SIZE; }

        // A guest function run to its end on a copy of the registers (as options_screen.cpp's).
        void guestCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, const uint32_t *args, int count)
        {
            if (!runtime || !runtime->hasFunction(address))
                return;
            PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(address);
            if (!fn)
                return;
            const R5900Context saved = *ctx;
            for (int i = 0; i < count; ++i)
                SET_GPR_U32(ctx, 4 + i, args[i]);
            ctx->pc = address;
            runtime->eeScheduler().beginHostCall();
            fn(rdram, ctx, runtime);
            runtime->eeScheduler().endHostCall();
            *ctx = saved;
        }
        void sound(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint16_t id)
        {
            const uint32_t args[] = {kSeManager, 0u, id, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u};
            guestCall(rdram, ctx, runtime, kSePlay, args, 7);
        }

        // A screen's click item acts with the call's registers (its sound).
        struct Call
        {
            uint8_t *rdram;
            R5900Context *ctx;
            PS2Runtime *runtime;
        };
        constexpr uint16_t kSeOk = 0x15Eu;  // the screens' OK
        constexpr uint32_t kTrg = 0x007474A0u + 0x1A0u; // GameWork's command word, pressed this frame
        constexpr uint32_t kRep = 0x007474A0u + 0x1B0u; // ... and its repeat word
        constexpr uint64_t kCmdOk = 1ull << 28;
        constexpr uint32_t kNoDraw = game::kIdentFlagNoDraw;
        // A press of OK alone, this frame (what a screen's move reads next): the game's own OK path for a click that
        // needs one after the screen's state was moved under it.
        void clearNoDraw(uint32_t e)
        {
            const uint32_t flags = rd32(e + ent::kFlags) & ~kNoDraw;
            std::memcpy(at(e + ent::kFlags), &flags, sizeof(flags));
        }
        void setNoDraw(uint32_t e)
        {
            const uint32_t flags = rd32(e + ent::kFlags) | kNoDraw;
            std::memcpy(at(e + ent::kFlags), &flags, sizeof(flags));
        }
        void pressOkAlone()
        {
            const uint64_t ok = kCmdOk, none = 0u;
            std::memcpy(at(kTrg), &ok, sizeof(ok));
            std::memcpy(at(kRep), &none, sizeof(none));
        }
        constexpr uint64_t kCmdL1 = 1ull << 36, kCmdR1 = 1ull << 40; // 0x3C3D50[36] = 0x4, [40] = 0x8 (L1, R1)

        // One item: the cursor value it is, and the layout entries (indices) whose drawn extents make it (none: the
        // screen's place gives it).
        constexpr int kItemEntries = 6, kItems = 14;
        struct Item
        {
            int value;
            int entries[kItemEntries]; // -1 ends the list
        };
        struct Screen
        {
            const char *name;
            uint32_t move;
            bool (*active)(uint32_t self); // the state the items take the mouse in
            uint32_t cursor;               // the cursor field
            int width;                     // 1 (signed byte) or 2 (signed halfword)
            int itemCount;
            Item items[kItems];
            uint32_t layout = 0u;          // the items' cIDBase: the screen object + this
            bool (*allows)(uint32_t self, int value) = nullptr; // a value the screen cannot take now (a list's rows
                                                                 // past its end) is no item
            // A cursor of more than one field (the value encodes them), instead of cursor / width.
            int (*read)(uint32_t self) = nullptr;
            void (*write)(uint32_t self, int value) = nullptr;
            // Items with no entries: where they are (the game positions them from a table, or an entry not drawn).
            bool (*place)(uint32_t self, uint32_t entries, int value, menu_mouse::Rect &out) = nullptr;
            // Items with entries: the drawn extent changed or refused (false: no item).
            bool (*adjust)(uint32_t self, uint32_t entries, int value, menu_mouse::Rect &r) = nullptr;
            // Click items (no cursor place): a left click does this, hovering takes nothing (menu_mouse::hover).
            void (*action)(const Call &call, uint32_t self, int value) = nullptr;
            // A click item pointed at (K, Nov 28: no light and no sound felt wrong): the move sound when it becomes the
            // one pointed at, and this lights it, at the screen's own cIDBase_move (onLayoutMove). One light on the
            // screen at a time (K: never two): it hides the game's own there.
            void (*lit)(uint32_t self, int value) = nullptr;
            // A part the screen scrolls itself with the wheel (K, Nov 28: the roulette's list from the slots): where it
            // is, the drawn extent of these entries (-1 ends; the wheel steps no d-pad there), and its scroll by the
            // notches (+ up).
            int zone[12] = {-1};
            void (*wheel)(const Call &call, uint32_t self, int notches) = nullptr;
        };

        // The light of the click item pointed at: put on at the screen layout's cIDBase_move (0x2AAA40), each update's
        // last call on the screen's own layout (0x16223C the roulette setup, 0x169214 the shop, 0x16DBC8 Techniques), so
        // after the update has set its entries' flags and places for the frame (buck_breaker puts its frame there too).
        struct Light
        {
            uint32_t self = 0u;
            void (*fn)(uint32_t self, int value) = nullptr;
            int value = 0;
            uint32_t stamp = 0u;
        };
        Light g_light;
        uint32_t g_observeCalls = 0u;
        void (*g_pointedLit)(uint32_t, int) = nullptr; // what was pointed at (its light and value): the sound on a change
        int g_pointedValue = 0;
        uint32_t g_markerShop = 0u; // a shop whose tab marker the light moved (put back once unlit)
        // An entry a light hid that the screen's update does not set each frame (its flag put back once unlit).
        struct Hidden
        {
            uint32_t layout = 0u, entry = 0u;
            bool was = false;
        };
        Hidden g_hidden;
        void hideUntilUnlit(uint32_t layout, uint32_t e)
        {
            if (g_hidden.entry != e)
                g_hidden = {layout, e, (rd32(e + ent::kFlags) & kNoDraw) != 0u};
            setNoDraw(e);
        }
        void unhide()
        {
            if (g_hidden.entry && !g_hidden.was)
                clearNoDraw(g_hidden.entry);
            g_hidden = {};
        }

        // An entry's box where it would draw, drawn or not: its draw position (+0x50 / +0x54, kept by the layout's
        // move for entries not drawn too: K's F6 dumps) is its centre, its size +0x68 / +0x6C (K's save state of Nov
        // 24: the pause labels), times its draw scale.
        bool entryBox(uint32_t e, menu_mouse::Rect &out)
        {
            if (!valid(e, ent::kSize))
                return false;
            const float x = rdf(e + ent::kDrawX), y = rdf(e + ent::kDrawY), w = rdf(e + 0x68u), h = rdf(e + 0x6Cu);
            float sx = rdf(e + ent::kDrawSclX), sy = rdf(e + ent::kDrawSclY);
            if (!std::isfinite(sx) || sx <= 0.0f)
                sx = 1.0f;
            if (!std::isfinite(sy) || sy <= 0.0f)
                sy = 1.0f;
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w < 1.0f || h < 1.0f ||
                w > 512.0f || h > 448.0f)
                return false;
            out = {x - w * sx * 0.5f, y - h * sy * 0.5f, x + w * sx * 0.5f, y + h * sy * 0.5f};
            return true;
        }

        // The stage-clear map (cSubScrMap, kind 3, vtable 0x41F5E0; K's F6 dump 8). Its move 0x164140 runs mode +0x64:
        // 0 func_001641B8 (the map alone), 1 func_00164238 (the list once +0x5B == +0x5C == 2), 2 / 3 func_001643F8 (the
        // list at once; K, Nov 28: the stage-clear menu, which mode 1 alone missed). Both lists: up / down on the repeat
        // word move +0x130 (halfword) with 0x15F, 0..3 wrapping, but 1..3 in func_001643F8 while GameWork +0x584 bit 6
        // is set (no Save); OK 0x15E. Rows: entries 30..33 (y 197 / 241 / 285 / 331, x 344..484), 0..3 top down.
        constexpr uint32_t kMapMove = 0x00164140u;
        bool mapActive(uint32_t self)
        {
            const uint8_t mode = *at(self + 0x64u);
            return (mode == 1u && static_cast<int8_t>(*at(self + 0x5Bu)) == 2 && static_cast<int8_t>(*at(self + 0x5Cu)) == 2) ||
                   mode == 2u || mode == 3u;
        }
        bool mapAllows(uint32_t, int value) { return value != 0 || ((rd32(0x007474A0u + 0x584u) >> 6) & 1u) == 0u; }
        // The shop's entrance (cSubScrShopEntrance, kind 8, vtable 0x41FC60; dump 11). Its move 0x1682C8, in state +0x5A
        // == 1: +0x91 (signed byte) 0 the left choice, 1 the right one (left / right on the trigger word, from either), -1
        // the bottom one (down; up from it goes to 0), each with 0x15F; OK 0x15E: -1 leaves (+0x5A = 2), 0 / 1 enter (+0x60
        // = 7). Left (Buy): entries 8, 11; right (Sell): 7, 10; bottom (Leave): 9, 12. Entries 4-6 are the selection's
        // frame, which moves to the choice selected: never part of an item (K, Nov 28: with it Buy covered Sell and the
        // two took the cursor from each other every frame).
        bool entranceActive(uint32_t self) { return *at(self + 0x5Au) == 1u; }
        // The shop (cSubScrShopMain, kind 7, vtable 0x41FDF8; dumps 12-15). Its move 0x16AE38 runs state +0x5A (jump table
        // 0x41FD90); states 3 / 4 / 5 call func_0016B1F8 with the list's length (the word at 0x5FEC68, +0x202, +0x204), which
        // in sub-state +0x5B == 1 moves the row +0x1D2 (halfword, 0..5 on screen) on up / down with 0x15F, scrolling +0x1D0
        // past the ends (left / right page). The list is its own cIDBase at +0xD0 (cIDBase_trans a0 = s4 + 0xD0 at
        // 0x16ADF8); its rows are entries 25..30 (x 23.5..318.5, y 151.5 / 184.5 ... 316.5), the rows past the list's end
        // no items.
        bool shopListActive(uint32_t self)
        {
            const uint8_t state = *at(self + 0x5Au);
            return state >= 3u && state <= 5u && static_cast<int8_t>(*at(self + 0x5Bu)) == 1;
        }
        bool shopListAllows(uint32_t self, int value)
        {
            const uint8_t state = *at(self + 0x5Au);
            int16_t half;
            int32_t length = 0;
            if (state == 3u)
                length = static_cast<int32_t>(rd32(0x005FEC68u));
            else
            {
                std::memcpy(&half, at(self + (state == 4u ? 0x202u : 0x204u)), 2);
                length = half;
            }
            int16_t top;
            std::memcpy(&top, at(self + 0x1D0u), 2);
            return value < length - top;
        }

        // The shop's category tabs (state +0x5A == 1, its move from 0x16AE7C): left / right on the trigger word move +0x1B4
        // (byte) with 0x15F, 0..3 wrapping (0..1 while cSubScr +0xEDD == 1); OK 0x15E. The update (0x168E70) puts the
        // tab's marker (entry +0x88) at x = the float table 0x41FE50[+0x1B4]: 19 / 148 / 278 / 407, y 21..55 as drawn
        // (dumps 13-15). A tab: from its x to the next one's (the last as wide, to the screen's edge).
        constexpr float kShopTabX[4] = {19.0f, 148.0f, 278.0f, 407.0f};
        int shopEdd()
        {
            const uint32_t sub = rd32(0x003BD930u) & PS2_RAM_MASK; // cSubScr
            return valid(sub, 0xEE0u) ? static_cast<int8_t>(*at(sub + 0xEDDu)) : -1;
        }
        bool shopTabsAllow(uint32_t, int value)
        {
            const int edd = shopEdd();
            return edd >= 0 && value >= 0 && value <= (edd == 1 ? 1 : 3);
        }
        bool shopTabPlace(uint32_t, uint32_t, int value, menu_mouse::Rect &out)
        {
            if (value < 0 || value > 3)
                return false;
            const float x1 = value < 3 ? kShopTabX[value + 1] : std::fmin(512.0f, kShopTabX[3] + (kShopTabX[3] - kShopTabX[2]));
            out = {kShopTabX[value], 21.0f, x1, 55.0f};
            return true;
        }
        // The tabs' OK (0x16AFC0..0x16B034): cSubScr +0xEDD == 0 (four tabs): 0..2 open their lists (+0x1D2 = +0x1D0 = 0,
        // +0x5A = 2: the update slides the list in, then +0x5A = 3 / 4 / 5 by +0x1B4), 3 leaves (+0x5A = 7); +0xEDD == 1
        // (two): 0 its list, 1 leaves; any other +0xEDD leaves.
        bool shopListTab(int tab)
        {
            const int edd = shopEdd();
            return (edd == 0 && tab >= 0 && tab <= 2) || (edd == 1 && tab == 0);
        }
        // Another tab while a list is open (K, Nov 28: the mouse into another tab, Q / E and L1 / R1, no prompts): the way
        // the list's own Cancel goes back to the tabs (func_00169258's +0x5B == 4 with nothing bought: +0x5A = 6, the
        // update slides the list out and gives +0x5A = 1, +0x5B = 0; the "set it now?" question after a buy, +0x5B = 3,
        // stays for the real Cancel), then on the tabs that tab (one frame for the update to put its marker there) and
        // the tabs' OK.
        int g_shopPending = -1, g_shopStep = 0;
        uint32_t g_shopSelf = 0u;
        void shopSwitch(const Call &call, uint32_t self, int tab)
        {
            g_shopPending = tab;
            g_shopStep = 0;
            g_shopSelf = self;
            *at(self + 0x5Au) = 6u;
            sound(call.rdram, call.ctx, call.runtime, kSeMove);
        }
        void shopTabClick(const Call &call, uint32_t self, int value)
        {
            if (shopListActive(self) && value != static_cast<int8_t>(*at(self + 0x1B4u)))
                shopSwitch(call, self, value);
        }
        bool shopTabsActive(uint32_t self) { return *at(self + 0x5Au) == 1u && g_shopPending < 0; }
        // A tab pointed at with a list open: the tabs' marker (entry +0x88, its x the local +0x38) where the tabs would
        // put it for that tab (0x41FE50); the list's own tab gets it back once nothing is pointed at (the update places
        // it on the tabs only, 0x168E70).
        // Its width as the tabs give it (0x168E9C / 0x168FD0): scale x (+0x40) 1.0, 0.67 (0x3F2B851F) on the Leave tab
        // (K, Nov 28: the full width stuck out past EXIT).
        void shopMarkerAt(uint32_t self, int tab)
        {
            const uint32_t marker = rd32(self + 0x88u) & PS2_RAM_MASK;
            const float x = rdf(0x0041FE50u + 4u * static_cast<uint32_t>(tab));
            if (tab < 0 || tab > 3 || !valid(marker, ent::kSize) || !std::isfinite(x))
                return;
            std::memcpy(at(marker + 0x38u), &x, sizeof(x));
            const uint32_t scale = shopListTab(tab) ? 0x3F800000u : 0x3F2B851Fu;
            std::memcpy(at(marker + 0x40u), &scale, sizeof(scale));
        }
        void shopTabLit(uint32_t self, int value)
        {
            shopMarkerAt(self, value);
            g_markerShop = self;
        }
        // Each move call, before the items: the switch under way, or L1 / R1 in a list (the lists test neither).
        void shopStep(const Call &call, uint32_t self)
        {
            const uint8_t state = *at(self + 0x5Au);
            if (g_shopPending >= 0)
            {
                if (self != g_shopSelf || (state != 6u && state != 1u))
                    g_shopPending = -1; // something else took the screen (Start leaves from 6)
                else if (state == 1u && g_shopStep == 0)
                {
                    *at(self + 0x1B4u) = static_cast<uint8_t>(g_shopPending);
                    g_shopStep = 1;
                }
                else if (state == 1u)
                {
                    sound(call.rdram, call.ctx, call.runtime, kSeOk);
                    if (shopListTab(g_shopPending))
                    {
                        std::memset(at(self + 0x1D2u), 0, 2);
                        std::memset(at(self + 0x1D0u), 0, 2);
                        *at(self + 0x5Au) = 2u;
                    }
                    else
                        *at(self + 0x5Au) = 7u;
                    g_shopPending = -1;
                }
                return;
            }
            if (!shopListActive(self))
                return;
            uint64_t trg;
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            const int step = (trg & kCmdR1) ? 1 : (trg & kCmdL1) ? -1 : 0;
            if (step == 0)
                return;
            const int now = static_cast<int8_t>(*at(self + 0x1B4u));
            const int tabs = shopEdd() == 1 ? 2 : 4;
            for (int i = 1; i < tabs; ++i)
            {
                const int tab = ((now + step * i) % tabs + tabs) % tabs;
                if (shopListTab(tab))
                {
                    if (tab != now)
                        shopSwitch(call, self, tab);
                    return;
                }
            }
        }
        // The buy / sell question (K's F6 dumps of Nov 28, 17:43): func_0016B1F8's +0x5B == 2 (OK on an item whose name
        // has colour set 6), left / right on the repeat word flip +0x1D4 (byte: 0 Yes, 1 No) with 0x15F, OK 0x15E (Yes
        // buys / sells), Cancel back to the list; +0x5B == 3 the same with +0x1D4 (the question after a buy). The shop's
        // own layout: Yes entries 11 / 12 (text 0x2003 and its shadow, x 73..105), No 13 / 14 (0x2004, x 197..221), y
        // 400..430; the hand that marks the answer (entry 10, 32 wide) at x = the float table 0x41FE78[+0x1D4] (62 / 186,
        // func_00169258), so an answer reaches left to its hand.
        bool shopAskActive(uint32_t self)
        {
            const uint8_t state = *at(self + 0x5Au);
            const int8_t sub = static_cast<int8_t>(*at(self + 0x5Bu));
            return state >= 3u && state <= 5u && (sub == 2 || sub == 3);
        }
        bool shopAskAdjust(uint32_t, uint32_t, int value, menu_mouse::Rect &r)
        {
            const float hand = rdf(0x0041FE78u + 4u * static_cast<uint32_t>(value));
            if (std::isfinite(hand) && hand > 0.0f && hand < 512.0f)
                r.x0 = std::fmin(r.x0, hand - 16.0f);
            return true;
        }
        // Techniques (cSubScrWaza, kind 1, vtable 0x41FF44: move 0x16DF38, update 0x16C730; dumps 5-6; layout
        // id/local/us/idsubscrwaza_us.idd, record = entry). State +0x5A == 0, the slots: column +0x284 (0 / 1, left / right)
        // and row +0x25C (bytes; up / down skip slots func_001FB830 says are out). Column 0 (the chain): boxes entries
        // 14..19, rows 0..5, as many as the chain has drawn. Column 1: boxes 32..36, rows 0..4 (4 is Down + A, the
        // bottom; the move keeps the column's rows -1..4). Row -1, either column, is RETURN (OK there leaves, 0x16E1F8):
        // its frame entry 45 (99 x 50 at (59, 397), drawn only when lit), bottom left. Buck Breaker's slot (on): one row
        // step above column 1's row 0, the cursor there buck_breaker's own (value 15). Value = column * 8 + row, -1 RETURN.
        constexpr int kWazaBuck = 15;
        bool techniquesActive(uint32_t self) { return *at(self + 0x5Au) == 0u; }
        int techniquesRead(uint32_t self)
        {
            if (buck_breaker::onTechniquesSlot())
                return kWazaBuck;
            const int row = static_cast<int8_t>(*at(self + 0x25Cu));
            return row == -1 ? -1 : static_cast<int8_t>(*at(self + 0x284u)) * 8 + row;
        }
        void techniquesWrite(uint32_t self, int value)
        {
            if (value == kWazaBuck)
            {
                *at(self + 0x284u) = 1u;
                *at(self + 0x25Cu) = 0u;
                buck_breaker::setTechniquesSlot(true);
                return;
            }
            buck_breaker::setTechniquesSlot(false);
            if (value == -1)
            {
                *at(self + 0x25Cu) = 0xFFu;
                return;
            }
            *at(self + 0x284u) = static_cast<uint8_t>(value / 8);
            *at(self + 0x25Cu) = static_cast<uint8_t>(value % 8);
        }
        // Column 0's rows as left / right leave them (0x16E07C..0x16E0FC): up to +0x25D - 1 and up to the chain's
        // length (func_001FB830(0x569B70, 0): the word at *0x569B70 + 0x1D0; the row after the last move is the one
        // that adds a move), else -1.
        bool techniquesAllows(uint32_t self, int value)
        {
            if (value < 0 || value >= 8)
                return true;
            if (value > static_cast<int8_t>(*at(self + 0x25Du)) - 1)
                return false;
            const uint32_t chain = rd32(0x00569B70u) & PS2_RAM_MASK;
            return valid(chain + 0x1D0u) && value <= static_cast<int32_t>(rd32(chain + 0x1D0u));
        }
        bool techniquesPlace(uint32_t, uint32_t entries, int value, menu_mouse::Rect &out)
        {
            return value == -1 && entryBox(entries + ent::kSize * 45u, out);
        }
        bool techniquesAdjust(uint32_t, uint32_t entries, int value, menu_mouse::Rect &r)
        {
            if (value != kWazaBuck)
                return true;
            if (!buck_breaker::techniquesSlotShown())
                return false;
            const float step = rdf(entries + ent::kSize * 33u + ent::kDrawY) - rdf(entries + ent::kSize * 32u + ent::kDrawY);
            if (!(step > 10.0f && step < 100.0f))
                return false;
            r.y0 -= step;
            r.y1 -= step;
            return true;
        }
        // Its move list (state 1, the picker; its own cIDBase at +0x170, cIDBase_trans a0 = s4 + 0x170 at 0x16DD6C):
        // up / down move +0x25E (halfword, rows 0..7 on screen) with 0x15F, scrolling +0x260 past the ends; the list's
        // length is the word at 0x5FEC68 (0x5FEC58 + 0x10). Rows: entries 26, 25 ... 19 top down (y 110 + 33 * row,
        // x 174.7..339.1; 18 is the highlight).
        bool pickerActive(uint32_t self) { return *at(self + 0x5Au) == 1u; }
        // RETURN with the list open (K, Nov 28: it should work always): the list's Cancel (0x16ED34: 0x161, +0x5A = 0,
        // nothing else) without its sound, then RETURN's OK in the same move (+0x25C = -1, OK alone: 0x15E, +0x60 = 0xA,
        // +0x5A = 2). Lit: its frame (parts[0x18], +0xE0) shown, as the update shows it on row -1 (0x16C890).
        void pickerReturn(const Call &, uint32_t self, int)
        {
            *at(self + 0x5Au) = 0u;
            *at(self + 0x25Cu) = 0xFFu;
            pressOkAlone();
        }
        // ... and the list's highlight (+0x204, the picker layout's record 18) hidden meanwhile: one light at a time.
        void pickerReturnLit(uint32_t self, int)
        {
            const uint32_t frame = rd32(self + 0xE0u) & PS2_RAM_MASK, bar = rd32(self + 0x204u) & PS2_RAM_MASK;
            if (valid(frame, ent::kSize))
                clearNoDraw(frame);
            if (valid(bar, ent::kSize))
                hideUntilUnlit(self, bar);
        }
        bool pickerAllows(uint32_t self, int value)
        {
            int16_t top;
            std::memcpy(&top, at(self + 0x260u), 2);
            return value + top < static_cast<int32_t>(rd32(0x005FEC68u));
        }

        // The roulette setup (cSubScrGodReel, kind 2, vtable 0x41F388: move 0x162298, update 0x161D08; dump 7; layout
        // idsubscrgodreel_us.idd). State +0x5A == 0, the slots: row +0xEC (up / down, -1..4 wrapping) and column +0xED
        // (left / right), bytes, with 0x15F; OK 0x15E opens the list (+0x5A = 1), or on row -1 (RETURN: its frame entry
        // 33, parts[0x14] at +0xD0, 104 x 50 at (61, 401), bottom left) leaves. The update puts the slot highlight (+0x80,
        // drawn 149 x 41 about its place) at x = 0x41F3F8[column] (96 / 254), y = 0x41F3E0[row] (132 / 178 / 225 / 270 /
        // 317): the slots are those places. Value = column * 8 + row, -1 RETURN.
        constexpr float kReelX[2] = {96.0f, 254.0f}, kReelY[5] = {132.0f, 178.0f, 225.0f, 270.0f, 317.0f};
        uint32_t g_reelListFirst = 0u; // the screen whose list was clicked first (K, Nov 28): its slots take the move
        bool reelSlotsActive(uint32_t self) { return *at(self + 0x5Au) == 0u; }
        int reelSlotsRead(uint32_t self)
        {
            const int row = static_cast<int8_t>(*at(self + 0xECu));
            return row == -1 ? -1 : static_cast<int8_t>(*at(self + 0xEDu)) * 8 + row;
        }
        void reelSlotsWrite(uint32_t self, int value)
        {
            if (value == -1)
            {
                *at(self + 0xECu) = 0xFFu;
                return;
            }
            *at(self + 0xEDu) = static_cast<uint8_t>(value / 8);
            *at(self + 0xECu) = static_cast<uint8_t>(value % 8);
        }
        bool reelSlotPlace(uint32_t, uint32_t entries, int value, menu_mouse::Rect &out)
        {
            if (value == -1)
                return entryBox(entries + ent::kSize * 33u, out);
            const int column = value / 8, row = value % 8;
            if (column < 0 || column > 1 || row < 0 || row > 4)
                return false;
            out = {kReelX[column] - 74.5f, kReelY[row] - 20.5f, kReelX[column] + 74.5f, kReelY[row] + 20.5f};
            return true;
        }
        // Its move list (state 1): up / down move +0xEE (byte, rows 0..5 on screen) with 0x15F, scrolling +0xEF past the
        // ends (wrapping: up past the top to row 5 at +0xEF = length - 6, down past +0xEF + 5 = length - 1 to the top),
        // the list's length +0xF0. OK 0x15E: the move at +0xEE + +0xEF into the slot +0xEC / +0xED (func_001FC170) when its
        // name (parts[0xC + row]) has colour set 6, else 0x160; the list stays. Rows: entries 30, 29 ... 25 top down (x
        // 343..487, y 107 + 40.6 * row).
        bool reelListActive(uint32_t self) { return *at(self + 0x5Au) == 1u && g_reelListFirst != self; }
        bool reelListAllows(uint32_t self, int value)
        {
            return value + static_cast<int8_t>(*at(self + 0xEFu)) < static_cast<int8_t>(*at(self + 0xF0u));
        }
        // The list first (K, Nov 28: click in the list, then a slot): a row clicked while the slots have the cursor
        // opens the list there (as the slots' OK would, the slot's row from RETURN to 0), and while it is open so the
        // slots take the pointer (the slot under it is the one the move goes in) and a click there is the list's OK;
        // its rows then take a click only (no hover: on the way to the slots the pointer crosses them).
        bool reelBrowseActive(uint32_t self) { return *at(self + 0x5Au) == 0u; }
        // A row pointed at (K, Nov 28: from the slots too): the list's highlight (parts[1], +0x84) shown there, as the
        // update shows it in the list's state (0x162050) at the row's place (0x41F400[row], 0x161D80).
        void reelListLit(uint32_t self, int value)
        {
            const uint32_t bar = rd32(self + 0x84u) & PS2_RAM_MASK;
            const float y = rdf(0x0041F400u + 4u * static_cast<uint32_t>(value));
            if (value < 0 || value > 5 || !valid(bar, ent::kSize) || !std::isfinite(y))
                return;
            clearNoDraw(bar);
            std::memcpy(at(bar + 0x3Cu), &y, sizeof(y));
            // One highlight (K, Nov 28): the slots' (+0x80; the update sets its flag each frame) off meanwhile.
            const uint32_t slot = rd32(self + 0x80u) & PS2_RAM_MASK;
            if (valid(slot, ent::kSize))
                setNoDraw(slot);
        }
        // The list from the slots: the wheel scrolls it there (K, Nov 28), over its bar (entries 14..17), rows (25..30)
        // and arrows (31 / 32), as the arrows do.
        // RETURN with the list open (K, Nov 28): the list's Cancel (0x1626C4: 0x161, +0x5A = 0) without its sound, then
        // RETURN's OK in the same move (+0xEC = -1, OK alone: func_00162720 leaves). Lit: its frame (+0xD0) shown, as
        // the update shows it on row -1 (0x161F6C).
        void reelReturn(const Call &, uint32_t self, int)
        {
            *at(self + 0x5Au) = 0u;
            *at(self + 0xECu) = 0xFFu;
            if (g_reelListFirst == self)
                g_reelListFirst = 0u;
            pressOkAlone();
        }
        void reelReturnLit(uint32_t self, int)
        {
            const uint32_t frame = rd32(self + 0xD0u) & PS2_RAM_MASK, bar = rd32(self + 0x84u) & PS2_RAM_MASK;
            if (valid(frame, ent::kSize))
                clearNoDraw(frame);
            if (valid(bar, ent::kSize))
                setNoDraw(bar); // the list's highlight (its flag the update's each frame, 0x162050) off meanwhile
        }
        bool reelListOpen(uint32_t self) { return *at(self + 0x5Au) == 1u; }
        // A move set in a slot with the list clicked first (K, Nov 28: back to the slots then, nothing left selected):
        // the list's OK calls func_001FC170 (0x16265C) only when the move went in; the screen's next move call closes
        // the list as its Cancel does, without the sound.
        bool g_reelAssigned = false;
        void reelListFirst(const Call &call, uint32_t self, int value)
        {
            if (!reelListAllows(self, value))
                return;
            *at(self + 0xEEu) = static_cast<uint8_t>(value);
            if (static_cast<int8_t>(*at(self + 0xECu)) == -1)
                *at(self + 0xECu) = 0u;
            *at(self + 0x5Au) = 1u;
            g_reelListFirst = self;
            sound(call.rdram, call.ctx, call.runtime, kSeOk);
        }
        bool reelFirstActive(uint32_t self) { return *at(self + 0x5Au) == 1u && g_reelListFirst == self; }
        void reelListPick(const Call &call, uint32_t self, int value)
        {
            if (!reelListAllows(self, value) || static_cast<int8_t>(*at(self + 0xEEu)) == value)
                return;
            *at(self + 0xEEu) = static_cast<uint8_t>(value);
            sound(call.rdram, call.ctx, call.runtime, kSeMove);
        }
        bool reelFirstSlotsAllow(uint32_t, int value) { return value != -1; }
        // The list's orange arrows (entries 31 (417, 97) and 32 (416, 353), 18 x 14): a click moves the list one move
        // (K, Nov 28), with the slots or the list up; the row stays, its move changes.
        bool reelAnyActive(uint32_t self) { return *at(self + 0x5Au) <= 1u; }
        bool reelArrowAllows(uint32_t self, int value)
        {
            const int top = static_cast<int8_t>(*at(self + 0xEFu)), length = static_cast<int8_t>(*at(self + 0xF0u));
            return value < 0 ? top > 0 : top + 6 < length;
        }
        void reelScroll(const Call &call, uint32_t self, int value)
        {
            if (!reelArrowAllows(self, value))
                return;
            *at(self + 0xEFu) = static_cast<uint8_t>(static_cast<int8_t>(*at(self + 0xEFu)) + (value < 0 ? -1 : 1));
            sound(call.rdram, call.ctx, call.runtime, kSeMove);
        }
        void reelListWheel(const Call &call, uint32_t self, int notches)
        {
            for (int n = notches; n != 0; n += n > 0 ? -1 : 1)
                reelScroll(call, self, n > 0 ? -1 : 1); // up: toward the list's top
        }

        constexpr uint32_t kShopMove = 0x0016AE38u, kReelMove = 0x00162298u, kWazaMove = 0x0016DF38u;

        // The Techniques screen's hint lines, always ours there (K, Nov 29: our OPTIONS hints' look; lit when pointed; a
        // two-action hint such as "[L2] [R2] Cycle Style" not clickable; claude/menu-mouse.md "Techniques hints"). The
        // game's: three text entries with a shadow each (layout entries 47 / 48, 49 / 50, 51 / 52; K's F6 dumps 5 / 6),
        // messages of bank 3 (core_usa.bin's second MSD): 0x30F3 "[x][o]Change" and 0x30F6 "[x][o]Select" (OK), 0x30F5
        // "[tri]Exit" (cancel), 0x30F4 "[sq]Release" (the move's 0x16E124: GameWork +0x1A0 bit 30 on the chain's last rows),
        // ours 0x30FF (style_presets: Cycle Style, not clickable), 0x30D0 blank. A message: icon codes 0..13 (the icon
        // sheet's cells), letters as the menu font's, control codes 0x8000+ (their low nibble = halfwords with the code),
        // 0x8001 the end; found as cMessage_getMessageAddr (0x2AEAD0) does: *(*(0x3C23A4) + 4 * (id >> 12)) = the bank,
        // its 8-byte entries from +4 (offset from the bank). Each line's left end: the entry's draw x; its centre: the draw
        // y + 21.75 (dump 5: icons 380..399.5 at y 368, 401..420.5 at 389). The game's entries hidden (IDENT_FLAG_HIDDEN
        // 0x20000000) at the layout's cIDBase_move (after the update has set its own flags), their bits put back at the
        // next move, so the game's code sees its own.
        constexpr int kHintLines = 3, kHintFirstEntry = 47;
        constexpr uint32_t kHiddenFlag = 0x20000000u;
        constexpr uint32_t kHolderPtr = 0x003C23A4u;
        constexpr float kHintCentreDy = 21.75f;
        struct TechHints
        {
            uint32_t layout = 0u;               // the screen whose hints are ours now
            uint32_t entries[2 * kHintLines] = {}; // the game's text / shadow entries
            bool hidden[2 * kHintLines] = {};   // their own HIDDEN bits, recorded as we hid them
            bool recorded = false;
            bool sent = false;                  // our lines went to the overlay this frame
            std::vector<std::pair<int, int>> where; // the overlay items of each line (last send)
            int lineOf[kHintLines] = {-1, -1, -1}; // the line of each sent hint
            int lit = -1;                       // the line the mouse points at
            uint32_t press[kHintLines] = {};    // each line's press (the trigger word bit), 0 = not clickable
            options_overlay::LineHint hints[kHintLines];
            int count = 0;
            std::string text[kHintLines][options_overlay::LineHint::kParts], art[kHintLines][options_overlay::LineHint::kParts];
        };
        TechHints g_tech;

        // A bank-3 hint message's parts (icons -> art, letters -> words). False: no message there.
        bool hintParts(uint16_t id, TechHints &t, int line)
        {
            const uint32_t holder = rd32(kHolderPtr);
            if (!valid(holder, 0x40u))
                return false;
            const uint32_t bank = rd32(holder + 4u * (id >> 12)) & PS2_RAM_MASK;
            if (!valid(bank, 0x100u))
                return false;
            const uint32_t text = bank + rd32(bank + 8u * (id & 0xFFFu) + 4u);
            if (!valid(text, 2u))
                return false;
            options_overlay::LineHint &h = t.hints[line];
            h.count = 0;
            std::string word;
            const auto flush = [&]() {
                while (!word.empty() && word.back() == ' ')
                    word.pop_back();
                if (!word.empty() && h.count < options_overlay::LineHint::kParts)
                {
                    t.text[line][h.count] = word;
                    t.art[line][h.count].clear();
                    h.parts[h.count++] = {nullptr, nullptr};
                }
                word.clear();
            };
            for (uint32_t a = text; a < text + 2u * 96u;)
            {
                uint16_t c;
                std::memcpy(&c, at(a), 2);
                if (c == 0x8001u)
                    break;
                if (c >= 0x8000u)
                {
                    a += 2u * std::max(1u, static_cast<uint32_t>(c & 0xFu));
                    continue;
                }
                a += 2u;
                if (c <= 13u)
                {
                    flush();
                    if (h.count < options_overlay::LineHint::kParts)
                    {
                        t.art[line][h.count] = button_prompts::menuIconArt(c);
                        t.text[line][h.count].clear();
                        h.parts[h.count++] = {nullptr, nullptr};
                    }
                    continue;
                }
                char ch = 0;
                if (c >= 0x40u && c < 0x5Au)
                    ch = static_cast<char>('A' + (c - 0x40u));
                else if (c >= 0x5Au && c < 0x74u)
                    ch = static_cast<char>('a' + (c - 0x5Au));
                else if (c >= 0x36u && c < 0x40u)
                    ch = static_cast<char>('0' + (c - 0x36u));
                else
                    switch (c)
                    {
                    case 0x0Eu: ch = '+'; break;
                    case 0x10u: case 0x35u: ch = ' '; break;
                    case 0x1Fu: ch = '-'; break;
                    case 0x21u: ch = '.'; break;
                    case 0x23u: ch = '!'; break;
                    case 0x27u: ch = '\''; break;
                    case 0x2Du: ch = '/'; break;
                    case 0x31u: ch = ':'; break;
                    case 0x7Eu: ch = ','; break;
                    default: break; // a code we don't draw ("<7d>": the blank)
                    }
                if (ch && !(ch == ' ' && word.empty()))
                    word.push_back(ch);
            }
            flush();
            // The strings are kept in t: point the parts at them now that none moves.
            for (int p = 0; p < h.count; ++p)
                h.parts[p] = !t.art[line][p].empty()    ? options_overlay::LineHint::Part{t.art[line][p].c_str(), nullptr}
                             : !t.text[line][p].empty() ? options_overlay::LineHint::Part{nullptr, t.text[line][p].c_str()}
                                                        : options_overlay::LineHint::Part{}; // a button with no image: left out
            return h.count > 0;
        }
        // The game's HIDDEN bits back (they are its own while its move and update run).
        void techHintsRestore()
        {
            if (!g_tech.recorded)
                return;
            for (int i = 0; i < 2 * kHintLines; ++i)
                if (valid(g_tech.entries[i], ent::kSize))
                {
                    const uint32_t flags = rd32(g_tech.entries[i] + ent::kFlags);
                    const uint32_t back = g_tech.hidden[i] ? flags | kHiddenFlag : flags & ~kHiddenFlag;
                    std::memcpy(at(g_tech.entries[i] + ent::kFlags), &back, 4);
                }
            g_tech.recorded = false;
        }
        // The lines the game shows now (its entries not hidden by it), as ours; their clickable places from the last send.
        int g_stylePointed = -1; // the Style row's word pointed at (its move sound on a change)
        void techHintsCollect(uint32_t self)
        {
            techHintsRestore();
            TechHints &t = g_tech;
            if (t.layout != self)
                t.where.clear(), t.lit = -1;
            t.layout = self;
            t.count = 0;
            t.sent = false;
            const uint32_t entries = rd32(self + idb::kEnt) & PS2_RAM_MASK;
            const int32_t total = static_cast<int32_t>(rd32(self + idb::kEntNum));
            if (!valid(entries) || total < kHintFirstEntry + 2 * kHintLines)
                return;
            for (int i = 0; i < 2 * kHintLines; ++i)
                t.entries[i] = entries + ent::kSize * static_cast<uint32_t>(kHintFirstEntry + i);
            for (int line = 0; line < kHintLines; ++line)
            {
                const uint32_t e = t.entries[2 * line];
                if ((rd32(e + ent::kFlags) & kHiddenFlag) != 0u)
                    continue; // the game hides this line
                uint16_t id;
                std::memcpy(&id, at(e + ent::kMsg), 2);
                if (id == 0xFFFFu || (id >> 12) != 3u || t.count >= kHintLines)
                    continue;
                const int slot = t.count;
                if (!hintParts(id, t, slot))
                    continue;
                options_overlay::LineHint &h = t.hints[slot];
                h.x = rdf(e + ent::kDrawX);
                h.y = rdf(e + ent::kDrawY) + kHintCentreDy;
                if (!std::isfinite(h.x) || !std::isfinite(h.y))
                    continue;
                t.press[slot] = id == 0x30F3u || id == 0x30F6u ? 1u << 28 : id == 0x30F5u ? 1u << 29 : id == 0x30F4u ? 1u << 30 : 0u;
                t.lineOf[slot] = line;
                ++t.count;
            }
        }
        // This frame's lines to the overlay (lit: the line pointed at), as the game's are hidden at its cIDBase_move.
        void techHintsSend(uint8_t *rdram)
        {
            TechHints &t = g_tech;
            if (test_mode::recording() || test_mode::replayFrame() != test_mode::kReplayIdle)
            {
                t.sent = false; // a case records or replays: the game's own hints, no guest writes (menu_mouse.h)
                return;
            }
            for (int i = 0; i < t.count; ++i)
                t.hints[i].lit = i == t.lit;
            std::vector<std::pair<int, int>> where;
            t.sent = t.count > 0 && options_screen::showLineHints(t.hints, t.count, static_cast<float>(rd32(0x003C1180u)), where);
            if (t.sent)
                t.where = std::move(where);
            (void)rdram;
        }
        // At the layout's cIDBase_move: the game's lines hidden while ours are up.
        void techHintsHide(uint32_t layout)
        {
            TechHints &t = g_tech;
            if (!t.sent || layout != t.layout || t.recorded)
                return;
            for (int i = 0; i < 2 * kHintLines; ++i)
            {
                if (!valid(t.entries[i], ent::kSize))
                    return;
                const uint32_t flags = rd32(t.entries[i] + ent::kFlags);
                t.hidden[i] = (flags & kHiddenFlag) != 0u;
                const uint32_t hide = flags | kHiddenFlag;
                std::memcpy(at(t.entries[i] + ent::kFlags), &hide, 4);
            }
            t.recorded = true;
        }
        // A line's clickable place: its overlay items' drawn boxes (the last send's).
        bool overlayItemsRect(const uint8_t *rdram, std::pair<int, int> range, menu_mouse::Rect &out)
        {
            const auto [first, last] = range;
            float box[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            bool any = false;
            for (int i = first; first >= 0 && i <= last; ++i)
            {
                float w[4];
                if (!GSPcsx2Backend::ScreenItemRect(static_cast<uint32_t>(i), w))
                    continue;
                box[0] = std::fmin(box[0], w[0]), box[1] = std::fmin(box[1], w[1]);
                box[2] = std::fmax(box[2], w[2]), box[3] = std::fmax(box[3], w[3]);
                any = true;
            }
            return any && menu_mouse::fromWindow(rdram, box, out);
        }
        bool techHintRect(const uint8_t *rdram, int hint, menu_mouse::Rect &out)
        {
            const TechHints &t = g_tech;
            if (hint < 0 || hint >= static_cast<int>(t.where.size()))
                return false;
            return overlayItemsRect(rdram, t.where[static_cast<size_t>(hint)], out);
        }
        const Screen kScreens[] = {
            {"stage-clear map", kMapMove, &mapActive, 0x130u, 2, 4, {{0, {30, -1}}, {1, {31, -1}}, {2, {32, -1}}, {3, {33, -1}}}, 0u,
             &mapAllows},
            {"shop entrance", 0x001682C8u, &entranceActive, 0x91u, 1, 3, {{0, {8, 11, -1}}, {1, {7, 10, -1}}, {-1, {9, 12, -1}}}},
            {"shop list", kShopMove, &shopListActive, 0x1D2u, 2, 6,
             {{0, {25, -1}}, {1, {26, -1}}, {2, {27, -1}}, {3, {28, -1}}, {4, {29, -1}}, {5, {30, -1}}}, 0xD0u, &shopListAllows},
            {"shop list's tabs", kShopMove, &shopListActive, 0u, 0, 4, {{0, {-1}}, {1, {-1}}, {2, {-1}}, {3, {-1}}}, 0u, &shopTabsAllow,
             nullptr, nullptr, &shopTabPlace, nullptr, &shopTabClick, &shopTabLit},
            {"shop tabs", kShopMove, &shopTabsActive, 0x1B4u, 1, 4, {{0, {-1}}, {1, {-1}}, {2, {-1}}, {3, {-1}}}, 0u, &shopTabsAllow,
             nullptr, nullptr, &shopTabPlace},
            {"shop question", kShopMove, &shopAskActive, 0x1D4u, 1, 2, {{0, {11, 12, -1}}, {1, {13, 14, -1}}}, 0u, nullptr, nullptr,
             nullptr, nullptr, &shopAskAdjust},
            {"Techniques", 0x0016DF38u, &techniquesActive, 0u, 0, 13,
             {{0, {14, -1}}, {1, {15, -1}}, {2, {16, -1}}, {3, {17, -1}}, {4, {18, -1}}, {5, {19, -1}}, {8, {32, -1}}, {9, {33, -1}},
              {10, {34, -1}}, {11, {35, -1}}, {12, {36, -1}}, {kWazaBuck, {32, -1}}, {-1, {-1}}},
             0u, &techniquesAllows, &techniquesRead, &techniquesWrite, &techniquesPlace, &techniquesAdjust},
            {"Techniques list", 0x0016DF38u, &pickerActive, 0x25Eu, 2, 8,
             {{0, {26, -1}}, {1, {25, -1}}, {2, {24, -1}}, {3, {23, -1}}, {4, {22, -1}}, {5, {21, -1}}, {6, {20, -1}}, {7, {19, -1}}},
             0x170u, &pickerAllows},
            {"Techniques list's RETURN", 0x0016DF38u, &pickerActive, 0u, 0, 1, {{-1, {-1}}}, 0u, nullptr, nullptr, nullptr,
             &techniquesPlace, nullptr, &pickerReturn, &pickerReturnLit},
            {"roulette setup", kReelMove, &reelSlotsActive, 0u, 0, 11,
             {{0, {-1}}, {1, {-1}}, {2, {-1}}, {3, {-1}}, {4, {-1}}, {8, {-1}}, {9, {-1}}, {10, {-1}}, {11, {-1}}, {12, {-1}}, {-1, {-1}}},
             0u, nullptr, &reelSlotsRead, &reelSlotsWrite, &reelSlotPlace},
            {"roulette setup's list", kReelMove, &reelBrowseActive, 0u, 0, 6,
             {{0, {30, -1}}, {1, {29, -1}}, {2, {28, -1}}, {3, {27, -1}}, {4, {26, -1}}, {5, {25, -1}}}, 0u, &reelListAllows, nullptr,
             nullptr, nullptr, nullptr, &reelListFirst, &reelListLit, {14, 15, 16, 17, 25, 26, 27, 28, 29, 30, 31, 32}, &reelListWheel},
            {"roulette setup list", kReelMove, &reelListActive, 0xEEu, 1, 6,
             {{0, {30, -1}}, {1, {29, -1}}, {2, {28, -1}}, {3, {27, -1}}, {4, {26, -1}}, {5, {25, -1}}}, 0u, &reelListAllows},
            {"roulette setup list (first)", kReelMove, &reelFirstActive, 0u, 0, 6,
             {{0, {30, -1}}, {1, {29, -1}}, {2, {28, -1}}, {3, {27, -1}}, {4, {26, -1}}, {5, {25, -1}}}, 0u, &reelListAllows, nullptr,
             nullptr, nullptr, nullptr, &reelListPick, &reelListLit},
            {"roulette setup slots (list first)", kReelMove, &reelFirstActive, 0u, 0, 10,
             {{0, {-1}}, {1, {-1}}, {2, {-1}}, {3, {-1}}, {4, {-1}}, {8, {-1}}, {9, {-1}}, {10, {-1}}, {11, {-1}}, {12, {-1}}}, 0u,
             &reelFirstSlotsAllow, &reelSlotsRead, &reelSlotsWrite, &reelSlotPlace},
            {"roulette setup list's RETURN", kReelMove, &reelListOpen, 0u, 0, 1, {{-1, {-1}}}, 0u, nullptr, nullptr, nullptr,
             &reelSlotPlace, nullptr, &reelReturn, &reelReturnLit},
            {"roulette setup arrows", kReelMove, &reelAnyActive, 0u, 0, 2, {{-1, {31, -1}}, {1, {32, -1}}}, 0u, &reelArrowAllows, nullptr,
             nullptr, nullptr, nullptr, &reelScroll},
        };
        constexpr int kScreenCount = static_cast<int>(sizeof(kScreens) / sizeof(kScreens[0]));

        // One call per move call: every screen of that move in its state gives its items, one hover over them all (the
        // mouse's moves and clicks count once), the item under the pointer's screen acts.
        void observe(uint32_t move, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x300u))
                return;
            const Call call{rdram, ctx, runtime};
            ++g_observeCalls;
            if (move == kWazaMove)
                techHintsCollect(self);
            if (move == kShopMove)
                shopStep(call, self);
            if (move == kReelMove)
            {
                if (g_reelAssigned && g_reelListFirst == self && *at(self + 0x5Au) == 1u)
                    *at(self + 0x5Au) = 0u;
                g_reelAssigned = false;
                if (g_reelListFirst == self && *at(self + 0x5Au) != 1u)
                    g_reelListFirst = 0u;
            }

            constexpr int kMax = 40;
            uint32_t watched[24];
            int w = 0;
            int active[kScreenCount];
            uint32_t entriesOf[kScreenCount];
            int32_t countOf[kScreenCount];
            int screens = 0;
            for (int n = 0; n < kScreenCount; ++n)
            {
                const Screen &s = kScreens[n];
                if (s.move != move || !s.active(self))
                    continue;
                const uint32_t layout = self + s.layout;
                const uint32_t entries = rd32(layout + idb::kEnt) & PS2_RAM_MASK;
                const int32_t count = static_cast<int32_t>(rd32(layout + idb::kEntNum));
                if (!valid(entries) || count <= 0 || count > 512)
                    continue;
                active[screens] = n;
                entriesOf[screens] = entries;
                countOf[screens] = count;
                ++screens;
                for (int i = 0; i < s.itemCount; ++i)
                    for (int k = 0; k < kItemEntries && s.items[i].entries[k] >= 0; ++k)
                        if (s.items[i].entries[k] < count && w < 24)
                            watched[w++] = entries + ent::kSize * static_cast<uint32_t>(s.items[i].entries[k]);
                for (int k = 0; k < 12 && s.zone[k] >= 0; ++k)
                {
                    const uint32_t e = entries + ent::kSize * static_cast<uint32_t>(s.zone[k]);
                    bool seen = false;
                    for (int j = 0; j < w; ++j)
                        seen = seen || watched[j] == e;
                    if (!seen && s.zone[k] < count && w < 24)
                        watched[w++] = e;
                }
            }
            if (screens == 0)
            {
                if (move == kWazaMove)
                {
                    g_tech.lit = -1;
                    techHintsSend(rdram);
                }
                // The map alone (the pause's "Display map", mode 0: func_001641B8 backs on cancel, closes on Start): no
                // items, the pointer held so a right click is its cancel (K, Nov 29).
                if (move == kMapMove && *at(self + 0x64u) == 0u)
                    menu_mouse::hover(rdram, nullptr, 0);
                return;
            }
            // Every entry of the items measured (menu_mouse keeps each one's last drawn extent).
            menu_mouse::watch(watched, w);
            std::array<menu_mouse::Rect, kMax> rects{};
            std::array<int, kMax> owner{}, values{};
            bool clicks[kMax] = {};
            int n_items = 0;
            for (int a = 0; a < screens; ++a)
            {
                const Screen &s = kScreens[active[a]];
                const uint32_t entries = entriesOf[a];
                for (int i = 0; i < s.itemCount && n_items < kMax; ++i)
                {
                    const Item &item = s.items[i];
                    if (s.allows && !s.allows(self, item.value))
                        continue;
                    menu_mouse::Rect r{1e9f, 1e9f, -1e9f, -1e9f};
                    bool any = false;
                    if (item.entries[0] < 0)
                        any = s.place && s.place(self, entries, item.value, r);
                    for (int k = 0; k < kItemEntries && item.entries[k] >= 0; ++k)
                    {
                        const int index = item.entries[k];
                        if (index >= countOf[a])
                            continue;
                        const uint32_t e = entries + ent::kSize * static_cast<uint32_t>(index);
                        menu_mouse::Rect rel;
                        if (!menu_mouse::drawn(e, rel, true)) // on screen now (the no-draw flag is no guide)
                            continue;
                        const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
                        if (!std::isfinite(dx) || !std::isfinite(dy))
                            continue;
                        r = {std::fmin(r.x0, dx + rel.x0), std::fmin(r.y0, dy + rel.y0), std::fmax(r.x1, dx + rel.x1), std::fmax(r.y1, dy + rel.y1)};
                        any = true;
                    }
                    if (any && item.entries[0] >= 0 && s.adjust)
                        any = s.adjust(self, entries, item.value, r);
                    if (!any)
                        continue;
                    rects[static_cast<size_t>(n_items)] = r;
                    owner[static_cast<size_t>(n_items)] = active[a];
                    values[static_cast<size_t>(n_items)] = item.value;
                    clicks[n_items] = s.action != nullptr;
                    ++n_items;
                }
            }
            // The Techniques screen's clickable hint lines (ours: techHints*).
            constexpr int kHintOwner = -1000;
            for (int i = 0; move == kWazaMove && i < g_tech.count && n_items < kMax; ++i)
                if (g_tech.press[i] && techHintRect(rdram, i, rects[static_cast<size_t>(n_items)]))
                {
                    owner[static_cast<size_t>(n_items)] = kHintOwner - i;
                    values[static_cast<size_t>(n_items)] = i;
                    clicks[n_items] = true;
                    ++n_items;
                }
            // The Style row's words (style_presets; K, Nov 29: None and the letters clickable, as the keyboard's 0-4): the
            // font draws one glyph per character of "Style: None / S / E / X / Y" (27, spaces too: K's F6 dump 5, entry
            // 54 = id 0x23), None glyphs 7..10, the letters 14 / 18 / 22 / 26; each word padded to the spaces round it.
            constexpr int kStyleOwner = -2000;
            if (move == kWazaMove)
            {
                const uint32_t row = style_presets::styleRowEntry();
                menu_mouse::glyphsWatch(row);
                const std::vector<menu_mouse::Rect> &glyph = menu_mouse::glyphs();
                static constexpr int kFirst[5] = {7, 14, 18, 22, 26}, kLast[5] = {10, 14, 18, 22, 26};
                if (!row)
                    style_presets::pointStyle(-1);
                for (int p = 0; row && glyph.size() == 27u && p < 5 && n_items < kMax; ++p)
                {
                    const menu_mouse::Rect &a = glyph[static_cast<size_t>(kFirst[p] - 1)], &b = glyph[static_cast<size_t>(kLast[p])];
                    menu_mouse::Rect r{a.x0, std::fmin(a.y0, b.y0), b.x1, std::fmax(a.y1, b.y1)}; // the space before, the word
                    if (kLast[p] + 1 < 27)
                        r.x1 = glyph[static_cast<size_t>(kLast[p] + 1)].x1; // and the space after
                    rects[static_cast<size_t>(n_items)] = r;
                    owner[static_cast<size_t>(n_items)] = kStyleOwner - p;
                    values[static_cast<size_t>(n_items)] = p;
                    clicks[n_items] = true;
                    ++n_items;
                }
            }
            // The first screen in its state with a part it scrolls itself: that part's drawn extent.
            menu_mouse::Rect zone{1e9f, 1e9f, -1e9f, -1e9f};
            int zoneScreen = -1;
            for (int a = 0; a < screens && zoneScreen < 0; ++a)
            {
                const Screen &s = kScreens[active[a]];
                for (int k = 0; k < 12 && s.zone[k] >= 0; ++k)
                {
                    const uint32_t e = entriesOf[a] + ent::kSize * static_cast<uint32_t>(s.zone[k]);
                    menu_mouse::Rect rel;
                    if (s.zone[k] >= countOf[a] || !menu_mouse::drawn(e, rel, true))
                        continue;
                    const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
                    if (!std::isfinite(dx) || !std::isfinite(dy))
                        continue;
                    zone = {std::fmin(zone.x0, dx + rel.x0), std::fmin(zone.y0, dy + rel.y0), std::fmax(zone.x1, dx + rel.x1),
                            std::fmax(zone.y1, dy + rel.y1)};
                    zoneScreen = active[a];
                }
            }
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects.data(), n_items, clicks, zoneScreen >= 0 ? &zone : nullptr);
            if (h.wheel != 0 && zoneScreen >= 0 && kScreens[zoneScreen].wheel)
                kScreens[zoneScreen].wheel(call, self, h.wheel);
            const bool onStyle = h.item >= 0 && owner[static_cast<size_t>(h.item)] <= kStyleOwner;
            const bool onHint = h.item >= 0 && owner[static_cast<size_t>(h.item)] <= kHintOwner && !onStyle;
            if (move == kWazaMove)
            {
                const int style = onStyle && h.pointing ? kStyleOwner - owner[static_cast<size_t>(h.item)] : -1;
                if (style >= 0 && style != g_stylePointed)
                    sound(rdram, ctx, runtime, kSeMove);
                g_stylePointed = style;
                style_presets::pointStyle(style);
                if (onStyle && h.click)
                    style_presets::pickStyle(kStyleOwner - owner[static_cast<size_t>(h.item)]); // its sound: the switch's
                const int hint = onHint && h.pointing ? kHintOwner - owner[static_cast<size_t>(h.item)] : -1;
                if (hint >= 0 && hint != g_tech.lit)
                    sound(rdram, ctx, runtime, kSeMove);
                g_tech.lit = hint;
                if (onHint && h.click)
                {
                    // The line's button alone this frame (what the move reads next), as its press would be.
                    const uint64_t press = g_tech.press[kHintOwner - owner[static_cast<size_t>(h.item)]], none = 0u;
                    std::memcpy(at(kTrg), &press, sizeof(press));
                    std::memcpy(at(kRep), &none, sizeof(none));
                    g_tech.lit = -1;
                }
                techHintsSend(rdram);
            }
            if (onHint || onStyle)
            {
                g_pointedLit = nullptr; // one light: the hint's (or the style word's)
                if (g_light.self == self)
                    g_light = {};
                return;
            }
            const int pointed = h.item >= 0 && h.pointing && clicks[h.item] ? owner[static_cast<size_t>(h.item)] : -1;
            if (pointed < 0 || !kScreens[pointed].lit)
            {
                g_pointedLit = nullptr;
                if (g_light.self == self)
                    g_light = {};
            }
            else
            {
                const int value = values[static_cast<size_t>(h.item)];
                if (kScreens[pointed].lit != g_pointedLit || value != g_pointedValue)
                    sound(rdram, ctx, runtime, kSeMove);
                g_pointedLit = kScreens[pointed].lit;
                g_pointedValue = value;
                g_light = {self, kScreens[pointed].lit, value, g_observeCalls};
            }
            if (h.item < 0)
                return;
            const Screen &s = kScreens[owner[static_cast<size_t>(h.item)]];
            const int value = values[static_cast<size_t>(h.item)];
            if (s.action)
            {
                if (h.click)
                {
                    g_light = {};
                    s.action(call, self, value);
                }
                return;
            }
            if (!h.take)
                return;
            const int now = s.read ? s.read(self)
                            : s.width == 2 ? static_cast<int16_t>(rd32(self + s.cursor) & 0xFFFFu) : static_cast<int8_t>(*at(self + s.cursor));
            if (value == now)
                return;
            if (s.write)
                s.write(self, value);
            else if (s.width == 2)
            {
                const int16_t v = static_cast<int16_t>(value);
                std::memcpy(at(self + s.cursor), &v, 2);
            }
            else
                *at(self + s.cursor) = static_cast<uint8_t>(static_cast<int8_t>(value));
            sound(rdram, ctx, runtime, kSeMove);
        }
    }

    // The title (cR020, r020.rel: room-DLL code linked at 0x799080, so recompiler hooks in recomp/modules/r020.toml, flag
    // menu_mouse; claude/menu-mouse.md "Title"). Its layout is the cIDBase at +0x80 (cIDBase_getIDWork 0x2AA410 finds an
    // entry by id: entries *(+4), count *(+0xC), the in-use bit 31 of +0x2C, the id the signed byte +0x2A).
    namespace
    {
        constexpr uint32_t kTitleLayout = 0x80u;
        constexpr uint64_t kCmdLeft = 1ull << 27, kCmdRight = 1ull << 26; // repeat word bits 0x08000000 / 0x04000000

        uint32_t entryById(uint32_t layout, int id)
        {
            const uint32_t entries = rd32(layout + idb::kEnt) & PS2_RAM_MASK;
            const int32_t count = static_cast<int32_t>(rd32(layout + idb::kEntNum));
            if (!valid(entries) || count <= 0 || count > 512)
                return 0u;
            for (int32_t i = 0; i < count; ++i)
            {
                const uint32_t e = entries + ent::kSize * static_cast<uint32_t>(i);
                if ((rd32(e + ent::kFlags) & 0x80000000u) != 0u && static_cast<int8_t>(*at(e + 0x2Au)) == id)
                    return e;
            }
            return 0u;
        }

        // The pointed side item's light (K, Nov 29: the pulse moves to it, one light): TitleID (0x799A98) turns each item's
        // glow phase into its glow entry's alpha (+0x4F) every frame, last thing before cIDBase_move on the title's layout
        // (0x799E0C), so there the two alphas swap: the pointed item pulses, the selected centre one shows the others'.
        struct TitleLight
        {
            uint32_t layout = 0u, selected = 0u, pointed = 0u; // the layout, the two glow entries
            uint32_t stamp = 0u;
        };
        TitleLight g_titleLight;
        uint32_t g_titleCalls = 0u;
        int g_titlePointed = -1;  // the place pointed at last call while it selected (the move sound on a change)
        int g_titleWheel = 0;     // wheel notches not yet given (+ = right): one left / right a call while it selects
        uint32_t g_titleWheelSelf = 0u;

        // titleGameSel (0x79A498, modes: cursor +0x14) and titleLevelSel (0x79B0E0, difficulties: cursor +0x1C), each a
        // carousel: step +2 == 1 takes left / right on the repeat word (+0x1B0 bits 27 / 26: the cursor -1 / +1, 0..2
        // wrapping, 0x161) and OK / Start on the trigger word after 4 frames; the selected item is then slid to the centre
        // (steps 2 / 3; SetPos_ModeID / SetPos_LevelID: x 256 + {0, 188, -192}[(i - cursor) mod 3], so i == cursor + 1
        // is the right one). Items: each one's entries' drawn extents (modes: ids 0x31 + 3i .. 0x33 + 3i, the glow 0x31 +
        // 3i; difficulties: the ids at +0x50 + 0xC i .. +0x58 + 0xC i, the glow the middle one: TitleID's 0x21 / 0x24 /
        // 0x27, 0xC for Hard locked, whose ids are then 0xB..0xD and which never glows). K (Nov 29): the centre item's
        // click is OK, a side item's click is the game's own left / right, the wheel steps left / right, right click backs.
        void titleCarousel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, bool difficulty)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x100u))
                return;
            ++g_titleCalls;
            if (g_titleWheelSelf != self)
                g_titleWheel = 0;
            g_titleWheelSelf = self;
            const uint32_t layout = self + kTitleLayout;
            const uint8_t step = *at(self + 2u);
            const int cursor = static_cast<int32_t>(rd32(self + (difficulty ? 0x1Cu : 0x14u)));
            // Neither selecting nor sliding: hands off the mouse (K, Nov 29: the load screen opened from the title took
            // no mouse; this function still runs under it, and its watch / hover replaced the load screen's each frame).
            if (step < 1u || step > 3u)
            {
                g_titleWheel = 0;
                if (g_titleLight.layout == layout)
                    g_titleLight = {};
                return;
            }
            uint32_t entries[3][3] = {};
            uint32_t watched[9];
            int w = 0;
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 3; ++k)
                {
                    const int id = difficulty ? static_cast<int32_t>(rd32(self + 0x50u + 0xCu * i + 4u * k)) : 0x31 + 3 * i + k;
                    entries[i][k] = entryById(layout, id);
                    if (entries[i][k])
                        watched[w++] = entries[i][k];
                }
            menu_mouse::watch(watched, w);
            const bool selecting = step == 1u && cursor >= 0 && cursor <= 2;
            const bool hardLocked = difficulty && static_cast<int32_t>(rd32(self + 0x68u)) == 0xB;
            menu_mouse::Rect rects[3];
            int values[3];
            bool clicks[3] = {};
            int n = 0;
            for (int i = 0; selecting && i < 3; ++i)
            {
                menu_mouse::Rect r{1e9f, 1e9f, -1e9f, -1e9f};
                bool any = false;
                for (int k = 0; k < 3; ++k)
                {
                    const uint32_t e = entries[i][k];
                    menu_mouse::Rect rel;
                    if (!e || !menu_mouse::drawn(e, rel, true))
                        continue;
                    const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
                    if (!std::isfinite(dx) || !std::isfinite(dy))
                        continue;
                    r = {std::fmin(r.x0, dx + rel.x0), std::fmin(r.y0, dy + rel.y0), std::fmax(r.x1, dx + rel.x1), std::fmax(r.y1, dy + rel.y1)};
                    any = true;
                }
                if (!any)
                    continue;
                rects[n] = r;
                values[n] = i;
                clicks[n] = i != cursor;
                ++n;
            }
            // The wheel anywhere on the screen while it selects or slides (notches kept through the slide).
            const bool wheelOn = step >= 1u && step <= 3u;
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks, wheelOn ? &everywhere : nullptr);
            if (!wheelOn || !h.active)
                g_titleWheel = 0;
            g_titleWheel = std::clamp(g_titleWheel - h.wheel, -3, 3); // a notch up = left

            // K (Nov 29): pointing at any item (the centre one too) plays the menus' move sound, the bloop; the swoosh is
            // the game's own, when an item slides to the centre. Kept as a place (0 centre, 1 right, 2 left), and only
            // while it selects: the pointer still on the item that just slid in is no change.
            const int pointed = h.item >= 0 && h.pointing ? values[h.item] : -1;
            if (selecting)
            {
                const int place = pointed >= 0 ? (pointed - cursor + 3) % 3 : -1;
                if (place >= 0 && place != g_titlePointed)
                    sound(rdram, ctx, runtime, kSeMove);
                g_titlePointed = place;
            }
            const int glow = difficulty ? 1 : 0;
            if (pointed >= 0 && pointed != cursor && !(hardLocked && pointed == 2) && entries[pointed][glow] && entries[cursor][glow])
                g_titleLight = {layout, entries[cursor][glow], entries[pointed][glow], g_titleCalls};
            else if (g_titleLight.layout == layout)
                g_titleLight = {};

            int dir = 0;
            if (h.item >= 0 && h.click && clicks[h.item])
                dir = values[h.item] == (cursor + 1) % 3 ? 1 : -1;
            else if (selecting && g_titleWheel != 0)
            {
                dir = g_titleWheel > 0 ? 1 : -1;
                g_titleWheel -= dir;
            }
            if (dir == 0 || !selecting)
                return;
            g_titleLight = {};
            uint64_t rep;
            std::memcpy(&rep, at(kRep), sizeof(rep));
            rep = (rep & ~(kCmdLeft | kCmdRight)) | (dir > 0 ? kCmdRight : kCmdLeft);
            std::memcpy(at(kRep), &rep, sizeof(rep));
        }
        void onTitleModes(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { titleCarousel(rdram, ctx, runtime, false); }
        void onTitleDifficulty(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { titleCarousel(rdram, ctx, runtime, true); }

        // titlePressWait (0x79A050), step +2 == 1: OK or Start on the trigger word (0x79A204) leaves "Press Start". K (Nov
        // 29): a left click anywhere is Start there (one item, the whole screen: its click holds OK).
        void onTitlePress(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x100u))
                return;
            if (*at(self + 2u) != 1u)
                return; // not waiting for Start: hands off the mouse (another screen may have it)
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            menu_mouse::hover(rdram, &everywhere, 1);
        }

        // "Load / Save Completed" (cMcLoad / cMcSave::complete, 0x7C29E8 / 0x7C6458; K, Nov 29: had to be waited out):
        // OK or cancel skip it once its timer is under 0x50 of 90 (0x7C2A88 / 0x7C653C), so a click anywhere is OK.
        void onMcDone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x110u) || rd32(self + 0xF4u) > 1u)
                return;
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            menu_mouse::hover(rdram, &everywhere, 1);
        }

        // The memory card screens (McPort.rel, linked at 0x7C0080: hooks in recomp/modules/mcport.toml, flag menu_mouse;
        // claude/menu-mouse.md "Load / save"). cMcLoad and cMcSave are cMcSys: the layout the cIDBase at +0x20 (SetIdDisp
        // 0x7C8950 and friends take ids), displayed while +0x74 bit 30 is set; the step +0xF0, its substep +0xF4.
        constexpr uint32_t kMcLayout = 0x20u;
        constexpr uint16_t kSeMcMove = 0x161u; // what the lists' up / down and the questions' left / right play
        bool mcShown(uint32_t self) { return (rd32(self + 0x74u) & 0x40000000u) != 0u; }
        // A drawn entry's extent in the game's 2D, moved by the world-position (+0x38 / +0x3C) difference from `place`:
        // where `moving` would be drawn at that place (the game's CopyIdWorldPos puts it there).
        bool drawnAt(uint32_t moving, uint32_t place, menu_mouse::Rect &out)
        {
            menu_mouse::Rect rel;
            if (!moving || !place || !menu_mouse::drawn(moving, rel, true))
                return false;
            const float dx = rdf(moving + ent::kDrawX), dy = rdf(moving + ent::kDrawY);
            const float ox = rdf(place + 0x38u) - rdf(moving + 0x38u), oy = rdf(place + 0x3Cu) - rdf(moving + 0x3Cu);
            if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(ox) || !std::isfinite(oy))
                return false;
            out = {dx + rel.x0 + ox, dy + rel.y0 + oy, dx + rel.x1 + ox, dy + rel.y1 + oy};
            return true;
        }
        bool drawnNow(uint32_t e, menu_mouse::Rect &out)
        {
            return drawnAt(e, e, out);
        }
        void unite(menu_mouse::Rect &r, const menu_mouse::Rect &add)
        {
            r = {std::fmin(r.x0, add.x0), std::fmin(r.y0, add.y0), std::fmax(r.x1, add.x1), std::fmax(r.y1, add.y1)};
        }

        // loadMenu (0x7C2130) / saveMenu (0x7C51A0): the 20 files, three rows shown: the top file +0xD4 (0..17), the row
        // +0xD8 (0..2), the file (top + row) mod 20. Substeps +0xF4 1 / 2 poll the card and read the pad (2): up / down on
        // the repeat word move the row, scrolling and wrapping at the ends (0x161); OK (+0xF4 = 4: the next frame takes
        // the file) or cancel (leaves). SetDisp (0x7C7348, each frame) puts the highlight, id 5, at id 6 + row's world
        // position; ids 0 / 1 are the scroll arrows (CursorAnim bobs them). Rows: id 5's drawn extent at ids 6 / 7 / 8;
        // the arrows click items scrolling the list one file, the row kept (as the roulette setup's, K Nov 28; no light).
        // Not in substep 4: there the next frame takes (top + row), so the row must not move under it.
        void onMcList(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x110u))
                return;
            const uint32_t substep = rd32(self + 0xF4u);
            const uint32_t layout = self + kMcLayout;
            const uint32_t marker = entryById(layout, 5), up = entryById(layout, 0), down = entryById(layout, 1);
            uint32_t places[3];
            uint32_t watched[3];
            int w = 0;
            for (uint32_t e : {marker, up, down})
                if (e)
                    watched[w++] = e;
            for (int r = 0; r < 3; ++r)
                places[r] = entryById(layout, 6 + r);
            menu_mouse::watch(watched, w);
            const bool active = (substep == 1u || substep == 2u) && mcShown(self);
            menu_mouse::Rect rects[5];
            int values[5];
            bool clicks[5] = {};
            int n = 0;
            for (int r = 0; active && r < 3; ++r)
                if (drawnAt(marker, places[r], rects[n]))
                    values[n++] = r;
            const uint32_t arrows[2] = {up, down};
            for (int a = 0; active && a < 2; ++a)
                if (drawnNow(arrows[a], rects[n]))
                {
                    values[n] = a == 0 ? -1 : 1;
                    clicks[n++] = true;
                }
            if (!active)
                return; // the card being read / a question up: hands off the mouse
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (h.item < 0)
                return;
            const int value = values[h.item];
            if (clicks[h.item])
            {
                if (!h.click)
                    return;
                int top = static_cast<int32_t>(rd32(self + 0xD4u)) + value;
                top = top < 0 ? 17 : top > 17 ? 0 : top; // the game's own range (up / down wrap to 17 / 0)
                const uint32_t v = static_cast<uint32_t>(top);
                std::memcpy(at(self + 0xD4u), &v, 4);
                sound(rdram, ctx, runtime, kSeMcMove);
                return;
            }
            if (!h.take || static_cast<int32_t>(rd32(self + 0xD8u)) == value)
                return;
            const uint32_t v = static_cast<uint32_t>(value);
            std::memcpy(at(self + 0xD8u), &v, 4);
            sound(rdram, ctx, runtime, kSeMcMove);
        }

        // setChoise (0x7C7E88, a1 = the window: 0x40 or 0x42), from SetDisp each frame a question is shown, after the
        // step that reads the pad: the choice +0x0C (1 Yes, 0 No; left / right flip it, 0x161) places the hand, id 0x50,
        // at 0x51 / 0x52 (window 0x40, texts 0x55 / 0x56) or 0x53 / 0x54 (window 0x42, texts 0x57 + 0x74 / 0x58 + 0x75).
        // Every card question (load, save, overwrite, format) is one. Yes / No as the shop's question (K, Nov 28: every
        // yes / no gets the same): the text and the hand at its place. Not while this frame's OK or cancel is down: the
        // step has just decided on +0x0C and takes it next frame.
        void onMcChoice(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            const uint32_t window = GPR_U32(ctx, 5);
            if (!g_ram || !valid(self, 0x110u) || (window != 0x40u && window != 0x42u))
                return;
            const uint32_t layout = self + kMcLayout;
            const bool small = window == 0x42u;
            const uint32_t hand = entryById(layout, 0x50);
            const uint32_t yesPlace = entryById(layout, small ? 0x53 : 0x51), noPlace = entryById(layout, small ? 0x54 : 0x52);
            const uint32_t texts[2][2] = {{entryById(layout, small ? 0x57 : 0x55), small ? entryById(layout, 0x74) : 0u},
                                          {entryById(layout, small ? 0x58 : 0x56), small ? entryById(layout, 0x75) : 0u}};
            uint32_t watched[5];
            int w = 0;
            for (uint32_t e : {hand, texts[0][0], texts[0][1], texts[1][0], texts[1][1]})
                if (e)
                    watched[w++] = e;
            menu_mouse::watch(watched, w);
            menu_mouse::Rect rects[2];
            int values[2];
            int n = 0;
            for (int i = 0; mcShown(self) && i < 2; ++i)
            {
                menu_mouse::Rect r{1e9f, 1e9f, -1e9f, -1e9f}, part;
                bool any = false;
                for (uint32_t t : texts[i])
                    if (drawnNow(t, part))
                    {
                        unite(r, part);
                        any = true;
                    }
                if (any && drawnAt(hand, i == 0 ? yesPlace : noPlace, part))
                    unite(r, part);
                if (!any)
                    continue;
                rects[n] = r;
                values[n++] = i == 0 ? 1 : 0;
            }
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n);
            uint64_t trg;
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            if (h.item < 0 || !h.take || (trg & (kCmdOk | (kCmdOk << 1))) != 0u)
                return;
            if (*at(self + 0x0Cu) == static_cast<uint8_t>(values[h.item]))
                return;
            *at(self + 0x0Cu) = static_cast<uint8_t>(values[h.item]);
            sound(rdram, ctx, runtime, kSeMcMove);
        }

        // Dialog boxes (cMessageWin; K, Nov 29: a click advances the text, choices hover-select; claude/menu-mouse.md
        // "Dialog boxes"). Every window shares the font drawer 0x5E7510: its draw func_002B1C80 (a0 = the window) draws
        // the text with cMessDrawFont_draw (0x2AF728) once or twice (the second when +0xA4 != 2); each option starts with
        // a 0xA8 code, whose handler func_002B00A0 (a0 = the drawer, its code at *(+0x64), the option in code[1]) draws
        // the marker at the selected one (+0x54). The window's move func_002B2438 runs state +0xC: 3 func_002B3D70 waits
        // for OK at a page's end, 4 func_002B3EC8 a row of choices (left / right, clamped to 0..count - 1), 5
        // func_002B4028 a column (up / down, wrapping); the choice +0x94 (halfword), count +0x96; their sound
        // cSnd_SeCallGlobal(window, 0, 0x15F, 0). The wait takes no pad while GameWork +0x5E4 (0x747A84) bit 4 is set,
        // the row while its bit 27 is; the column always does.
        constexpr uint32_t kFontDrawer = 0x005E7510u;
        constexpr uint32_t kSeGlobal = 0x002B46F0u;
        uint32_t g_dlgDrawn = 0u; // the window being drawn (its font draws are collected)
        int g_dlgPasses = 0;      // its font draws so far
        int g_dlgWheel = 0;
        uint32_t g_dlgWheelWindow = 0u;
        bool subScreenUp()
        {
            const uint32_t subScr = rd32(game::SubScr::kPointer) & PS2_RAM_MASK;
            return valid(subScr, 0x1000u) && (static_cast<int32_t>(rd32(subScr + game::SubScr::kKind)) >= 0 ||
                                               static_cast<int16_t>(rd32(subScr + game::SubScr::kOpen)) != 0);
        }
        uint32_t g_dlgPresses = 0u;
        // The window's draw, every frame it is up. With no sub screen up and no choice in it (state 4 / 5 have their
        // own items), a left click anywhere is OK whatever waits for it (K, Nov 29: the costume seller's "You have
        // marvelous taste." took Space but no click: its wait is not the window's state 3 alone). Each click while a
        // window is up is logged with its state (for the next one that takes none).
        void onDialogDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            if (!g_ram)
                return;
            g_dlgDrawn = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            g_dlgPasses = 0;
            menu_mouse::fontBegin(g_dlgDrawn);
            if (!valid(g_dlgDrawn, 0xB4u))
                return;
            const uint8_t state = *at(g_dlgDrawn + 0xCu);
            const bool sub = subScreenUp();
            if (state != 4u && state != 5u && !sub)
            {
                const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
                menu_mouse::hoverIfIdle(rdram, &everywhere, 1); // never over another menu's items
            }
            const ps2_host_input::MenuPointer p = ps2_host_input::menuPointer();
            if (p.presses != g_dlgPresses && p.active)
                KM_INFO(Input, "menu mouse: click with a dialog box up: window state " << static_cast<int>(state) << ", STA 0x"
                                                                                       << std::hex << rd32(0x007474A0u + 0x5E4u)
                                                                                       << (sub ? ", a sub screen up" : ""));
            g_dlgPresses = p.presses;
        }
        void onFontDraw(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            if (g_dlgDrawn && (GPR_U32(ctx, 4) & PS2_RAM_MASK) == kFontDrawer && g_dlgPasses < 2)
            {
                ++g_dlgPasses;
                menu_mouse::fontPass();
                return;
            }
            g_dlgDrawn = 0u; // another draw has the font now
            menu_mouse::fontEnd();
        }
        void onFontMarker(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t drawer = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !g_dlgDrawn || drawer != kFontDrawer)
                return;
            const uint32_t code = rd32(drawer + 0x64u) & PS2_RAM_MASK;
            if (!valid(code))
                return;
            uint16_t option;
            std::memcpy(&option, at(code + 2u), 2);
            menu_mouse::fontOption(option);
        }
        bool staBit(uint32_t bit) { return (rd32(0x007474A0u + 0x5E4u) & bit) != 0u; }
        // A page's end (state 3): a left click anywhere is OK (the whole screen one item). Bit 4 set or not (K, Nov 29:
        // the costume seller's "You have marvelous taste." took no click): whatever takes the pad then (the event's
        // script) gets the click's OK as it gets the pad's.
        void onDialogWait(uint8_t *rdram, R5900Context *, PS2Runtime *)
        {
            if (!g_ram)
                return;
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            menu_mouse::hover(rdram, &everywhere, 1);
        }
        void dialogChoice(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, bool column)
        {
            const uint32_t window = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(window, 0xB4u))
                return;
            menu_mouse::fontEnd(); // the window's last draw is complete
            g_dlgDrawn = 0u;
            if (g_dlgWheelWindow != window)
                g_dlgWheel = 0;
            g_dlgWheelWindow = window;
            int16_t choice, count;
            std::memcpy(&choice, at(window + 0x94u), 2);
            std::memcpy(&count, at(window + 0x96u), 2);
            menu_mouse::Rect found[menu_mouse::kFontMaxOptions], rects[menu_mouse::kFontMaxOptions];
            bool present[menu_mouse::kFontMaxOptions] = {};
            int values[menu_mouse::kFontMaxOptions];
            const bool off = !column && staBit(0x08000000u);
            const int options = off || count <= 0 ? 0 : menu_mouse::fontOptions(window, found, present, count);
            int n = 0;
            for (int i = 0; i < options; ++i)
                if (present[i])
                {
                    rects[n] = found[i];
                    values[n++] = i;
                }
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            // No option drawn (K, Nov 29, log + F6: "You have marvelous taste." stays in the column state 5, no 0xA8
            // option and no marker drawn, and OK moves it on): the whole screen is the one item, a click OK.
            if (n == 0 && !off)
            {
                menu_mouse::hover(rdram, &everywhere, 1);
                return;
            }
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, nullptr, n > 0 ? &everywhere : nullptr);
            if (!h.active)
                g_dlgWheel = 0;
            g_dlgWheel = std::clamp(g_dlgWheel - h.wheel, -3, 3); // a notch up = back one
            int next = choice;
            if (h.item >= 0 && h.take)
                next = values[h.item];
            else if (g_dlgWheel != 0 && count > 0)
            {
                const int step = g_dlgWheel > 0 ? 1 : -1;
                g_dlgWheel -= step;
                next = choice + step;
                next = column ? (next + count) % count : std::clamp(next, 0, count - 1); // as the game's own moves
            }
            if (next == choice || next < 0 || next >= count)
                return;
            const int16_t v = static_cast<int16_t>(next);
            std::memcpy(at(window + 0x94u), &v, 2);
            const uint32_t args[] = {window, 0u, kSeMove, 0u};
            guestCall(rdram, ctx, runtime, kSeGlobal, args, 4);
        }
        void onDialogRow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { dialogChoice(rdram, ctx, runtime, false); }
        void onDialogColumn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { dialogChoice(rdram, ctx, runtime, true); }

        // cIDBase_move on the title's layout: the pointed item's light (the glow alphas TitleID has just set swapped).
        bool titleLightAt(uint32_t layout)
        {
            if (!g_titleLight.layout || layout != g_titleLight.layout)
                return false;
            if (g_titleCalls - g_titleLight.stamp <= 1u && valid(g_titleLight.selected, ent::kSize) &&
                valid(g_titleLight.pointed, ent::kSize))
                std::swap(*at(g_titleLight.selected + 0x4Fu), *at(g_titleLight.pointed + 0x4Fu));
            return true;
        }
    }

    // Blackjack (claude/menu-mouse.md "Blackjack"). BlackJack_Main (0x1D1208, self in a0) runs the state +0x1804 from
    // the table 0x3BDF58, then draws (BlackJackId_Move / __Trans: the layout at +0x10, 45 CustomIDWorks at +0x60, 0x7C
    // each, a work's entry at its +4). The menus are states, the cursor the state itself, their sub-step +0x1808 (0 the
    // set-up, then input in the same call): bet 1 ADD BET (works 11, 12, 35), 2 MAX BET (9, 10, 36), 3 DEAL (13-15), 4
    // the bottom one (33, 34; OK refunds and leaves); play 6 HIT (7, 8), 7 STAND (5, 6), 8 DOUBLE DOWN (16-18). Each
    // takes right / left / up-down on the repeat word (0x15F) and OK / cancel on the trigger word, none while +0x1800
    // bit 1 (Select's rules page) is set. Their moves (bet +0x1814, its most +0x1810):
    //   1: right 2, left bet ? 3 : 2, up / down 4;  2: right bet ? 3 : 1, left 1, up / down 4;
    //   3: right 1, left 2 (both only while bet < most), up / down 4;  4: up / down bet ? 3 : 1;
    //   6: left / right 7, up / down 8 (+0x1800 bit 2);  7: left / right 6, up / down 8 (bit 2);  8: up / down 6.
    // The mouse: pointing at a button walks the cursor there one of those presses a call (the game moves and sounds it);
    // a click is OK there (after the walk). A button the cursor can't reach (DEAL with no bet...) is no item.
    namespace
    {
        constexpr uint32_t kBjState = 0x1804u, kBjStep = 0x1808u, kBjFlags = 0x1800u, kBjBet = 0x1814u, kBjMost = 0x1810u;
        constexpr uint32_t kBjWorks = 0x60u, kBjWorkSize = 0x7Cu;
        constexpr int kBjWorkCount = 45;
        constexpr uint64_t kCmdUp = 1ull << 24, kCmdDown = 1ull << 25, kCmdRightBit = 1ull << 26, kCmdLeftBit = 1ull << 27;
        struct BjButton
        {
            int state;
            int works[3];
        };
        constexpr BjButton kBjButtons[] = {{1, {11, 12, 35}}, {2, {9, 10, 36}}, {3, {13, 14, 15}}, {4, {33, 34, -1}},
                                           {6, {7, 8, -1}},   {7, {5, 6, -1}},   {8, {16, 17, 18}}};
        enum BjKey { kBjRight, kBjLeft, kBjVertical, kBjKeys };
        int bjNext(int state, int key, int bet, int most, bool doubleDown)
        {
            switch (state)
            {
            case 1: return key == kBjRight ? 2 : key == kBjLeft ? (bet ? 3 : 2) : 4;
            case 2: return key == kBjRight ? (bet ? 3 : 1) : key == kBjLeft ? 1 : 4;
            case 3: return key == kBjVertical ? 4 : bet < most ? (key == kBjRight ? 1 : 2) : -1;
            case 4: return key == kBjVertical ? (bet ? 3 : 1) : -1;
            case 6: return key == kBjVertical ? (doubleDown ? 8 : -1) : 7;
            case 7: return key == kBjVertical ? (doubleDown ? 8 : -1) : 6;
            case 8: return key == kBjVertical ? 6 : -1;
            default: return -1;
            }
        }
        // The first press of a shortest way from `from` to `to` (-1: none).
        int bjFirstKey(int from, int to, int bet, int most, bool doubleDown)
        {
            int first[9];
            std::fill(std::begin(first), std::end(first), -2);
            int queue[9], head = 0, tail = 0;
            first[from] = -1;
            queue[tail++] = from;
            while (head < tail)
            {
                const int at_ = queue[head++];
                if (at_ == to)
                    return first[at_];
                for (int key = 0; key < kBjKeys; ++key)
                {
                    const int next = bjNext(at_, key, bet, most, doubleDown);
                    if (next < 0 || next > 8 || first[next] != -2)
                        continue;
                    first[next] = first[at_] < 0 ? key : first[at_];
                    queue[tail++] = next;
                }
            }
            return -1;
        }
        int g_bjTarget = -1;     // the state the pointer asked for, walked to
        bool g_bjOkThere = false; // a click: OK once there
        void onBlackjack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, kBjBet + 4u))
                return;
            const int state = static_cast<int32_t>(rd32(self + kBjState));
            // The results (14 Win, 15 Lose, 16 Push, 17 Blackjack, 18 Five Card: OK or cancel on the trigger word skip
            // them, e.g. 0x1D3674; K, Nov 29): a click anywhere is OK.
            if (state >= 14 && state <= 18)
            {
                g_bjTarget = -1, g_bjOkThere = false;
                const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
                menu_mouse::hover(rdram, &everywhere, 1);
                return;
            }
            const bool betting = state >= 1 && state <= 4, playing = state >= 6 && state <= 8;
            if ((!betting && !playing) || (rd32(self + kBjFlags) & 2u) != 0u)
            {
                g_bjTarget = -1, g_bjOkThere = false;
                return;
            }
            const int bet = static_cast<int32_t>(rd32(self + kBjBet)), most = static_cast<int32_t>(rd32(self + kBjMost));
            const bool doubleDown = (rd32(self + kBjFlags) & 4u) != 0u;
            uint32_t watched[24];
            int w = 0;
            for (const BjButton &b : kBjButtons)
                for (const int work : b.works)
                    if (work >= 0 && work < kBjWorkCount && w < 24)
                        if (const uint32_t e = rd32(self + kBjWorks + kBjWorkSize * static_cast<uint32_t>(work) + 4u) & PS2_RAM_MASK; valid(e, ent::kSize))
                            watched[w++] = e;
            menu_mouse::watch(watched, w);
            menu_mouse::Rect rects[7];
            int states[7];
            bool clicks[7];
            int n = 0;
            for (const BjButton &b : kBjButtons)
            {
                if ((b.state <= 4) != betting || (b.state != state && bjFirstKey(state, b.state, bet, most, doubleDown) < 0))
                    continue;
                menu_mouse::Rect r{1e9f, 1e9f, -1e9f, -1e9f};
                bool any = false;
                for (const int work : b.works)
                {
                    if (work < 0)
                        continue;
                    const uint32_t e = rd32(self + kBjWorks + kBjWorkSize * static_cast<uint32_t>(work) + 4u) & PS2_RAM_MASK;
                    menu_mouse::Rect rel;
                    if (!valid(e, ent::kSize) || !menu_mouse::drawn(e, rel, true))
                        continue;
                    const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
                    if (!std::isfinite(dx) || !std::isfinite(dy))
                        continue;
                    r = {std::fmin(r.x0, dx + rel.x0), std::fmin(r.y0, dy + rel.y0), std::fmax(r.x1, dx + rel.x1), std::fmax(r.y1, dy + rel.y1)};
                    any = true;
                }
                if (!any)
                    continue;
                rects[n] = r;
                states[n] = b.state;
                clicks[n] = true;
                ++n;
            }
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (!h.active)
            {
                g_bjTarget = -1, g_bjOkThere = false;
                return;
            }
            // The pointer moved onto a button: walk there; off the buttons (or keys / a pad in use): stop walking.
            if (h.item < 0 || !h.pointing)
            {
                if (!g_bjOkThere)
                    g_bjTarget = -1;
            }
            else if (h.moved)
                g_bjTarget = states[h.item];
            if (h.item >= 0 && h.click)
            {
                g_bjTarget = states[h.item];
                g_bjOkThere = true;
            }
            if (g_bjTarget < 0)
                return;
            if (g_bjTarget == state)
            {
                g_bjTarget = -1;
                if (std::exchange(g_bjOkThere, false))
                {
                    const uint64_t ok = kCmdOk, none = 0u; // OK alone this call, as its press
                    std::memcpy(at(kTrg), &ok, sizeof(ok));
                    std::memcpy(at(kRep), &none, sizeof(none));
                }
                return;
            }
            const int key = bjFirstKey(state, g_bjTarget, bet, most, doubleDown);
            if (key < 0)
            {
                g_bjTarget = -1, g_bjOkThere = false;
                return;
            }
            uint64_t rep, trg;
            std::memcpy(&rep, at(kRep), sizeof(rep));
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            rep = (rep & ~(kCmdUp | kCmdDown | kCmdRightBit | kCmdLeftBit)) |
                  (key == kBjRight ? kCmdRightBit : key == kBjLeft ? kCmdLeftBit : kCmdDown);
            trg &= ~(kCmdOk | (kCmdOk << 1)); // no OK / cancel on the way
            std::memcpy(at(kRep), &rep, sizeof(rep));
            std::memcpy(at(kTrg), &trg, sizeof(trg));
        }
    }

    // Poker (claude/menu-mouse.md "Poker"). Poker_Main (0x1D7378, self in a0) runs the state byte +0x3024 from the
    // table 0x3BE000, its sub-step byte +0x3025; flags +0x3020 (bit 1: Select's rules page), bet +0x3034, its most
    // +0x3030; 77 CustomIDWorks at +0x60 (0x7C each, the entry at a work's +4); the panel at +0x25B0 (17 works at its
    // +0x60). The input states:
    //   1-4 the bet grid (the cursor the state; left / right and up / down each one move, both ways alike): 1 ADD BET
    //     (works 3-5) over 2 MAX BET (6-8), 3 DEAL (9-11) over 4 the bottom one (12-14). 1: L/R bet ? 3 : 4, U/D 2;
    //     2: L/R 4, U/D 1; 3: L/R 1 while bet < most, U/D 4; 4: L/R 2 while bet < most, U/D bet ? 3 : 1. OK 100 more...
    //   6 the cards: sub-step 1 the cursor +0x303C 0..4 (R +1 / L -1 wrapping, D to sub-step 2, OK holds / lets go the
    //     card), 2 DRAW (works 9-11; U back to 1, OK draws). The cards are 3D (no entries); under each its HOLD label,
    //     works 52 + 2i / 53 + 2i (y 272.5..295.5); work 46 the gold frame round the cursor's card (K's F6 of Nov 29:
    //     66.2 x 134.4 from y 128.7; the cards 58.6 wide on his screenshot, centred over their labels). A card's place:
    //     its label's centre, the frame's width, from the frame's top to the label's bottom.
    //   9, 17, 19 the panel's two choices: +0x3040, left / right toggle it: 0 = the left text (panel work 9, "Yes"),
    //     1 = the right one (10, "No"). The hand (work 8) is put by func_001DF7D0(panel, a), a != 0 at the left: the
    //     states start +0x3040 at 0 with a = 1 (0x1D9EA0 / 0x1DB07C / 0x1DB5F0), a toggle to 1 passes 0, back to 0
    //     passes 1 (0x1D9EF8...); cancel sets 1 with a = 0. (The first build had it the other way round, K Nov 29;
    //     K's F6 at 148 s has the hand at x 283.1, beside work 10: +0x3040 1 by the above.)
    //     OK / cancel also skip their waits (0x1DA0C0, 0x1DAFB8, 0x1DB350, 0x1DB8C4): with neither text drawn a click
    //     anywhere is OK.
    //   10 the intro: OK / cancel skip (0x1DA1F8): a click anywhere is OK.
    //   14 the panel's other two: +0x3040, left / right toggle it; 0 pulses panel work 2 (func_001DF048, the left pair
    //     2 / 3 at x 177), 1 work 4 (func_001DF0F0, the right pair 4 / 5 at x 338).
    // As Blackjack's: pointing walks the cursor there with the game's presses, a click is OK there.
    namespace
    {
        constexpr uint32_t kPkState = 0x3024u, kPkStep = 0x3025u, kPkFlags = 0x3020u, kPkBet = 0x3034u, kPkMost = 0x3030u;
        constexpr uint32_t kPkCursor = 0x303Cu, kPkSel = 0x3040u, kPkPanel = 0x25B0u;
        enum PkKey { kPkSide, kPkVertical };
        int pkGridNext(int state, int key, int bet, int most)
        {
            switch (state)
            {
            case 1: return key == kPkSide ? (bet ? 3 : 4) : 2;
            case 2: return key == kPkSide ? 4 : 1;
            case 3: return key == kPkVertical ? 4 : bet < most ? 1 : -1;
            case 4: return key == kPkVertical ? (bet ? 3 : 1) : bet < most ? 2 : -1;
            default: return -1;
            }
        }
        int pkGridFirstKey(int from, int to, int bet, int most)
        {
            if (from == to)
                return -1;
            for (int k = 0; k < 2; ++k)
                if (pkGridNext(from, k, bet, most) == to)
                    return k;
            for (int k = 0; k < 2; ++k) // two moves at most in a 2 x 2 grid
            {
                const int mid = pkGridNext(from, k, bet, most);
                if (mid > 0)
                    for (int k2 = 0; k2 < 2; ++k2)
                        if (pkGridNext(mid, k2, bet, most) == to)
                            return k;
            }
            return -1;
        }
        uint32_t pkWorkEntry(uint32_t base, int work)
        {
            const uint32_t e = rd32(base + 0x60u + 0x7Cu * static_cast<uint32_t>(work) + 4u) & PS2_RAM_MASK;
            return valid(e, ent::kSize) ? e : 0u;
        }
        // The drawn extent (this frame) of a group of works' entries.
        bool pkGroupRect(uint32_t base, const int *works, int count, menu_mouse::Rect &out)
        {
            menu_mouse::Rect r{1e9f, 1e9f, -1e9f, -1e9f};
            bool any = false;
            for (int i = 0; i < count; ++i)
            {
                const uint32_t e = pkWorkEntry(base, works[i]);
                menu_mouse::Rect rel;
                if (!e || !menu_mouse::drawn(e, rel, true))
                    continue;
                const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
                if (!std::isfinite(dx) || !std::isfinite(dy))
                    continue;
                r = {std::fmin(r.x0, dx + rel.x0), std::fmin(r.y0, dy + rel.y0), std::fmax(r.x1, dx + rel.x1), std::fmax(r.y1, dy + rel.y1)};
                any = true;
            }
            out = r;
            return any;
        }
        int g_pkTarget = -1; // where the pointer asked to go (the state's own numbering below)
        bool g_pkOkThere = false;
        uint32_t g_pkState = 0u; // the state the target belongs to
        void pkPress(uint64_t repBits, bool ok)
        {
            uint64_t rep, trg;
            std::memcpy(&rep, at(kRep), sizeof(rep));
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            if (ok)
                trg = kCmdOk, rep = 0u; // OK alone, as its press
            else
            {
                rep = (rep & ~((1ull << 24) | (1ull << 25) | (1ull << 26) | (1ull << 27))) | repBits;
                trg &= ~(kCmdOk | (kCmdOk << 1)); // no OK / cancel on the way
            }
            std::memcpy(at(kRep), &rep, sizeof(rep));
            std::memcpy(at(kTrg), &trg, sizeof(trg));
        }
        void onPoker(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, kPkPanel + 0x60u + 0x7Cu * 17u))
                return;
            const uint8_t state = *at(self + kPkState), step = *at(self + kPkStep);
            const uint32_t panel = self + kPkPanel;
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            if (g_pkState != state)
                g_pkTarget = -1, g_pkOkThere = false;
            g_pkState = state;
            if ((rd32(self + kPkFlags) & 2u) != 0u)
            {
                g_pkTarget = -1, g_pkOkThere = false;
                return; // the rules page
            }
            if (state == 10u)
            {
                menu_mouse::hover(rdram, &everywhere, 1);
                return;
            }
            // The items of this state: rects, the place each stands for, and where the cursor is now.
            menu_mouse::Rect rects[6];
            int places[6];
            int n = 0, now = -1;
            uint32_t watched[24];
            int w = 0;
            const auto watch = [&](uint32_t base, const int *works, int count)
            {
                for (int i = 0; i < count && w < 24; ++i)
                    if (const uint32_t e = pkWorkEntry(base, works[i]))
                        watched[w++] = e;
            };
            const int bet = static_cast<int32_t>(rd32(self + kPkBet)), most = static_cast<int32_t>(rd32(self + kPkMost));
            static constexpr int kGrid[4][3] = {{3, 4, 5}, {6, 7, 8}, {9, 10, 11}, {12, 13, 14}};
            static constexpr int kDraw[3] = {9, 10, 11};
            static constexpr int kPanelPairs[2][2] = {{2, 3}, {4, 5}};
            static constexpr int kPanelTexts[2] = {9, 10};
            if (state >= 1u && state <= 4u)
            {
                for (int b = 0; b < 4; ++b)
                    watch(self, kGrid[b], 3);
                menu_mouse::watch(watched, w);
                now = state;
                for (int b = 0; b < 4; ++b)
                    if ((b + 1 == state || pkGridFirstKey(state, b + 1, bet, most) >= 0) && pkGroupRect(self, kGrid[b], 3, rects[n]))
                        places[n++] = b + 1;
            }
            else if (state == 6u && (step == 1u || step == 2u))
            {
                static constexpr int kFrame = 46;
                for (int c = 0; c < 5; ++c)
                {
                    const int works[2] = {52 + 2 * c, 53 + 2 * c};
                    watch(self, works, 2);
                }
                watch(self, &kFrame, 1);
                watch(self, kDraw, 3);
                menu_mouse::watch(watched, w);
                now = step == 2u ? 5 : static_cast<int32_t>(rd32(self + kPkCursor));
                // The frame's last drawn size, for when it is not drawn (on DRAW, say).
                static menu_mouse::Rect s_frame;
                static bool s_haveFrame = false;
                menu_mouse::Rect frame;
                if (pkGroupRect(self, &kFrame, 1, frame) && frame.x1 > frame.x0 && frame.y1 > frame.y0)
                    s_frame = frame, s_haveFrame = true;
                frame = s_frame;
                const bool haveFrame = s_haveFrame;
                for (int c = 0; c < 5; ++c)
                {
                    const int works[2] = {52 + 2 * c, 53 + 2 * c};
                    menu_mouse::Rect label;
                    if (!pkGroupRect(self, works, 2, label))
                        continue;
                    rects[n] = label;
                    if (haveFrame) // the card above it too, the frame's size
                    {
                        const float centre = 0.5f * (label.x0 + label.x1), half = 0.5f * (frame.x1 - frame.x0);
                        rects[n] = {std::fmin(label.x0, centre - half), std::fmin(label.y0, frame.y0), std::fmax(label.x1, centre + half), label.y1};
                    }
                    places[n++] = c;
                }
                if (pkGroupRect(self, kDraw, 3, rects[n]))
                    places[n++] = 5;
            }
            else if (state == 9u || state == 17u || state == 19u || state == 14u)
            {
                const bool pairs = state == 14u;
                if (pairs)
                    watch(panel, &kPanelPairs[0][0], 4);
                else
                    watch(panel, kPanelTexts, 2);
                menu_mouse::watch(watched, w);
                now = static_cast<int32_t>(rd32(self + kPkSel));
                for (int o = 0; o < 2; ++o)
                {
                    // The left choice is 0, the right one 1 (9 / 17 / 19: the texts; 14: the pairs).
                    const bool drawnNow = pairs ? pkGroupRect(panel, kPanelPairs[o], 2, rects[n]) : pkGroupRect(panel, &kPanelTexts[o], 1, rects[n]);
                    if (drawnNow)
                        places[n++] = o;
                }
                if (n == 0 && !pairs)
                {
                    g_pkTarget = -1, g_pkOkThere = false;
                    menu_mouse::hover(rdram, &everywhere, 1); // a wait OK / cancel skips
                    return;
                }
            }
            else
            {
                g_pkTarget = -1, g_pkOkThere = false;
                return; // dealing, scoring...: hands off the mouse
            }
            bool clicks[6];
            std::fill(std::begin(clicks), std::end(clicks), true);
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (!h.active)
            {
                g_pkTarget = -1, g_pkOkThere = false;
                return;
            }
            if (h.item < 0 || !h.pointing)
            {
                if (!g_pkOkThere)
                    g_pkTarget = -1;
            }
            else if (h.moved)
                g_pkTarget = places[h.item];
            if (h.item >= 0 && h.click)
                g_pkTarget = places[h.item], g_pkOkThere = true;
            if (g_pkTarget < 0)
                return;
            if (g_pkTarget == now)
            {
                g_pkTarget = -1;
                if (std::exchange(g_pkOkThere, false))
                    pkPress(0u, true);
                return;
            }
            uint64_t bits = 0u;
            if (state >= 1u && state <= 4u)
            {
                const int key = pkGridFirstKey(now, g_pkTarget, bet, most);
                bits = key == kPkSide ? (1ull << 26) : key == kPkVertical ? (1ull << 25) : 0u;
            }
            else if (state == 6u)
            {
                if (g_pkTarget == 5)
                    bits = 1ull << 25; // down to DRAW
                else if (now == 5)
                    bits = 1ull << 24; // up to the cards
                else
                    bits = ((g_pkTarget - now + 5) % 5) <= 2 ? (1ull << 26) : (1ull << 27);
            }
            else
                bits = 1ull << 26; // the two choices: either side toggles
            if (bits == 0u)
            {
                g_pkTarget = -1, g_pkOkThere = false;
                return;
            }
            pkPress(bits, false);
        }
    }

    // Slot machine 2, "777 BIG CHANCE" (claude/menu-mouse.md "Slot machines"; K's stacks of Nov 29 21:00: Slot2_*).
    // Slot2_update (0x1E4D48, self in a0) runs the state +0x4 from the table 0x3BE140: 0 Slot2_UpdateBet, 1 StartReels,
    // 2 StopReels, 3 UpdatePayout, 4 endGameStep (leaving), 5 JudgeLines. UpdateBet's sub-step +0x8 1 takes the pad
    // once the three reels are idle (+0x118 / +0x200 / +0x2E8 bit 0): with no coin in (+0x3D2) cancel (29) leaves;
    // square (34) puts a coin in (up to 3, gold permitting); cancel takes one back; OK (28) or down spins with a coin in;
    // R1 (40) opens the pay table (sub-steps 2-4; 3 closes it on any face or shoulder button, 0x1E51EC).
    // UpdatePayout: a face button (32-35) held pays the rest at once (repeat word, 0x1E5E80...), one pressed moves a
    // ticket message on (0x1E60EC / 0x1E61E0).
    // The screen (K's screenshots of Nov 29, 4:3, 1756 x 1314; his F6 at 92.6 s): the coin lamps 3 / 2 / 1 / 2 / 3 down
    // the left and the lever on the right are the machine's own art (no layout entries); R1 PAYOUT is work 9 of the
    // owner's layout (self + 0x400, works at +0x50), drawn 417..507 x 392..432 in 4:3. The lamps and the lever are
    // measured on the screenshot in 4:3 units and placed as work 9 is drawn (narrowed in widescreen).
    // K's picks (Nov 29): a click on a lamp puts that many coins in (on 1 with one in: none); a click on the lever
    // spins; R1 PAYOUT opens the pay table and a click closes it; right click is the cancel button (the input side's:
    // with no coin in, leave); the left button held pays out at once.
    namespace
    {
        constexpr uint32_t kSl2State = 0x4u, kSl2Step = 0x8u, kSl2Coins = 0x3D2u, kSl2Works = 0x400u + 0x50u;
        constexpr uint32_t kSl2Reels[3] = {0x118u, 0x200u, 0x2E8u};
        constexpr int kSl2PayWork = 9;
        constexpr menu_mouse::Rect kSl2Pay{417.0f, 392.0f, 507.0f, 432.0f}; // work 9 in 4:3 (K's F6)
        // The screenshot's lamps (gold rims at x 114..251 px, arrows to 270; y 283-420, 433-570, 601-737, 769-905,
        // 919-1055 px) and lever (knob and shaft, x 1495..1750, y 190..760 px), at 3.4297 px / unit across, 2.933 down.
        struct SlotLamp
        {
            menu_mouse::Rect rect;
            int coins;
        };
        constexpr SlotLamp kSl2Lamps[5] = {{{33.2f, 96.5f, 78.7f, 143.2f}, 3}, {{33.2f, 147.6f, 78.7f, 194.3f}, 2},
                                           {{33.2f, 204.9f, 78.7f, 251.3f}, 1}, {{33.2f, 262.2f, 78.7f, 308.6f}, 2},
                                           {{33.2f, 313.3f, 78.7f, 359.7f}, 3}};
        constexpr menu_mouse::Rect kSl2Lever{435.9f, 64.8f, 510.3f, 259.1f};
        constexpr uint64_t kSlSquare = 1ull << 34, kSlCancel = 1ull << 29, kSlFace = 1ull << 33;
        int g_slTarget = -1;    // the coins a lamp asked for, until they are in
        int g_slPressedAt = -1; // the coins when the last square / cancel went in (unchanged since: it took nothing)
        bool g_slSpin = false;  // the lever was clicked: OK once the reels are idle
        void slPress(uint64_t trgBits, uint64_t repBits)
        {
            uint64_t rep, trg;
            std::memcpy(&rep, at(kRep), sizeof(rep));
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            trg |= trgBits, rep |= repBits;
            std::memcpy(at(kRep), &rep, sizeof(rep));
            std::memcpy(at(kTrg), &trg, sizeof(trg));
        }
        void onSlot2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, kSl2Works + 0x7Cu * 10u))
                return;
            const uint32_t state = rd32(self + kSl2State), step = rd32(self + kSl2Step);
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            const bool clickAnywhere[1] = {true};
            if (state != 0u || step != 1u)
                g_slTarget = -1, g_slPressedAt = -1, g_slSpin = false;
            if (state == 3u) // paying out: a click moves a ticket message on, the left button held pays at once
            {
                const menu_mouse::Hover h = menu_mouse::hover(rdram, &everywhere, 1, clickAnywhere);
                if (h.active)
                    slPress(h.click ? kSlFace : 0u, h.leftDown ? kSlFace : 0u);
                return;
            }
            if (state != 0u)
                return; // the reels running, the lines judged, leaving: hands off
            if (step >= 2u && step <= 4u) // the pay table: a click closes it once it is open
            {
                const menu_mouse::Hover h = menu_mouse::hover(rdram, &everywhere, 1, clickAnywhere);
                if (h.active && h.click && step == 3u)
                    slPress(kCmdR1, 0u);
                return;
            }
            if (step != 1u)
                return;
            // The items: the lamps (0-4), the lever (5), R1 PAYOUT (6), all where work 9 is drawn.
            menu_mouse::Rect rects[7];
            int what[7]; // coins for a lamp, -1 the lever, -2 PAYOUT
            int n = 0;
            const uint32_t pay = rd32(self + kSl2Works + 0x7Cu * kSl2PayWork + 4u) & PS2_RAM_MASK;
            menu_mouse::Rect rel;
            if (valid(pay, ent::kSize))
            {
                menu_mouse::watch(&pay, 1);
                const float dx = rdf(pay + ent::kDrawX), dy = rdf(pay + ent::kDrawY);
                if (menu_mouse::drawn(pay, rel, true) && std::isfinite(dx) && std::isfinite(dy) && rel.x1 > rel.x0 && rel.y1 > rel.y0)
                {
                    const menu_mouse::Rect payAt{dx + rel.x0, dy + rel.y0, dx + rel.x1, dy + rel.y1};
                    const float sx = (payAt.x1 - payAt.x0) / (kSl2Pay.x1 - kSl2Pay.x0), sy = (payAt.y1 - payAt.y0) / (kSl2Pay.y1 - kSl2Pay.y0);
                    const auto place = [&](const menu_mouse::Rect &r) {
                        return menu_mouse::Rect{payAt.x0 + (r.x0 - kSl2Pay.x0) * sx, payAt.y0 + (r.y0 - kSl2Pay.y0) * sy,
                                                payAt.x0 + (r.x1 - kSl2Pay.x0) * sx, payAt.y0 + (r.y1 - kSl2Pay.y0) * sy};
                    };
                    for (const SlotLamp &lamp : kSl2Lamps)
                        rects[n] = place(lamp.rect), what[n++] = lamp.coins;
                    rects[n] = place(kSl2Lever), what[n++] = -1;
                    rects[n] = payAt, what[n++] = -2;
                }
            }
            bool clicks[7];
            std::fill(std::begin(clicks), std::end(clicks), true);
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (!h.active)
            {
                g_slTarget = -1, g_slPressedAt = -1, g_slSpin = false;
                return;
            }
            const int coins = static_cast<int>(*reinterpret_cast<const uint16_t *>(at(self + kSl2Coins)));
            if (h.click && h.item >= 0)
            {
                const int w = what[h.item];
                g_slTarget = -1, g_slPressedAt = -1, g_slSpin = false;
                if (w == -1)
                    g_slSpin = true;
                else if (w == -2)
                    slPress(kCmdR1, 0u);
                else if (w != coins)
                    g_slTarget = w;
                else if (w == 1)
                    g_slTarget = 0; // 1 again with one coin in: none
            }
            bool idle = true;
            for (const uint32_t reel : kSl2Reels)
                idle = idle && (rd32(self + reel) & 1u) != 0u;
            if (!idle)
                return; // the game takes no pad until they are: the intent waits
            if (g_slSpin)
            {
                g_slSpin = false;
                if (coins > 0)
                    slPress(kCmdOk, 0u);
                return;
            }
            if (g_slTarget < 0)
                return;
            if (g_slTarget == coins || g_slPressedAt == coins) // there, or the last press took nothing (gold short)
            {
                g_slTarget = -1, g_slPressedAt = -1;
                return;
            }
            g_slPressedAt = coins;
            slPress(coins < g_slTarget ? kSlSquare : kSlCancel, 0u);
        }
    }

    // The dog race, "CHIHUAHUA RACE" (claude/menu-mouse.md "Dog race"; K's F6 dumps of Nov 29 at 368.9 / 405.0 /
    // 454.0 s). Its dispatch func_001EA1A8 (self in a0, every frame the race task runs) runs the state +0x4 from the
    // table 0x3BE528: 0 func_001EA1F8 (the pick and the bet), 1 func_001EA830 (the race), 2 func_001EB030 (the
    // results), 3 the fade out. State 0's sub-step +0x8 (table 0x42BCC0): 2 the pick: repeat-word up / down (24 / 25)
    // move the cursor +0x1B4 over the five dogs (wrapping), OK (trigger 28) picks it (sub-step 4), cancel (29) leaves;
    // 4 the bet: repeat up / down add / take back 500 gold (+0x1B8, up to +0x1BC), OK starts the race with a bet in,
    // cancel gives the bet back (sub-step 2). The race's sub-step 3 (table 0x42BCE0) is the running, after the 3-2-1.
    // The results read OK | cancel on the trigger word (0x1EB4E8, 0x1EB5A0).
    // The screen (self + 0x210: layout at +0x10, 45 works at +0x60 + 0x7C i, work i = entry i): row r's ball is work
    // 5 - r, its name 9 + r, its odds 14 + 3r .. 16 + 3r; the bet's up arrow 34, its down arrow 35 (drawn with a bet in);
    // the bottom text work 30 (shadow 44), message 0x101B "PLACE YOUR BET / [x][o]BEGIN RACE   [tri]CANCEL" (r000.dat's
    // message bank; the pick's 0x101A has no buttons).
    // K's picks (Nov 29): the dogs and the arrows take the mouse; the bet's hints ours and clickable, as the Techniques
    // screen's; a Fast Forward hint while the race runs (bottom right), the OK button or the left button held.
    namespace
    {
        constexpr uint32_t kDrState = 0x4u, kDrStep = 0x8u, kDrUi = 0x210u, kDrCursor = 0x1B4u;
        constexpr int kDrRows = 5, kDrUp = 34, kDrDown = 35, kDrText = 30, kDrShadow = 44;
        constexpr uint16_t kDrNewline = 0xA001u;
        constexpr float kDrLineTwo = 30.0f; // the text's second line starts this far below its draw y (dumps: 35.5)
        constexpr uint32_t kFastForward = 4u;
        int g_drTarget = -1; // the dog the pointer asked for (the pick)
        bool g_drOkThere = false;
        int g_drArrow = -1; // the bet's arrow held (0 up, 1 down) and when it next steps
        std::chrono::steady_clock::time_point g_drArrowNext;
        // The bet's hints, ours: the game's second line decoded (icons and words) and placed where it draws them.
        struct DrHints
        {
            options_overlay::LineHint hints[2];
            std::string text[2][options_overlay::LineHint::kParts], art[2][options_overlay::LineHint::kParts];
            uint64_t press[2] = {}; // each hint's trigger word bit, 0 = not clickable
            int count = 0, lit = -1, frames = 0;
            std::vector<std::pair<int, int>> where;
        };
        DrHints g_dr;

        // Message id's halfwords up to its end (0x8001), as cMessage_getMessageAddr finds it (hintParts' way).
        bool drMessage(uint16_t id, std::vector<uint16_t> &out)
        {
            out.clear();
            const uint32_t holder = rd32(kHolderPtr);
            if (!valid(holder, 0x40u))
                return false;
            const uint32_t bank = rd32(holder + 4u * (id >> 12)) & PS2_RAM_MASK;
            if (!valid(bank, 0x100u))
                return false;
            const uint32_t text = bank + rd32(bank + 8u * (id & 0xFFFu) + 4u);
            for (uint32_t a = text; valid(a, 2u) && a < text + 2u * 128u;)
            {
                uint16_t c;
                std::memcpy(&c, at(a), 2);
                if (c == 0x8001u)
                    return true;
                out.push_back(c);
                a += c >= 0x8000u ? 2u * std::max(1u, static_cast<uint32_t>(c & 0xFu)) : 2u;
            }
            return false;
        }
        char drChar(uint16_t c)
        {
            if (c >= 0x40u && c < 0x5Au)
                return static_cast<char>('A' + (c - 0x40u));
            if (c >= 0x5Au && c < 0x74u)
                return static_cast<char>('a' + (c - 0x5Au));
            if (c >= 0x36u && c < 0x40u)
                return static_cast<char>('0' + (c - 0x36u));
            switch (c)
            {
            case 0x10u: case 0x35u: return ' ';
            case 0x21u: return '.';
            case 0x23u: return '!';
            default: return 0;
            }
        }
        // The hints from the text's second line: a hint starts at each run of icons; placed at its first icon's draw
        // (the glyph draws of the last frame: one per halfword, icons too). False: not ready (nothing to send).
        bool drHintsBuild(uint32_t text)
        {
            DrHints &d = g_dr;
            d.count = 0;
            uint16_t id;
            std::memcpy(&id, at(text + ent::kMsg), 2);
            std::vector<uint16_t> m;
            if (id == 0xFFFFu || !drMessage(id, m))
                return false;
            size_t newline = m.size(), drawsBefore = 0u;
            for (size_t i = 0; i < m.size(); ++i)
            {
                if (m[i] == kDrNewline)
                {
                    newline = i;
                    break;
                }
                if (m[i] < 0x8000u)
                    ++drawsBefore;
            }
            if (newline == m.size())
                return false;
            const std::vector<menu_mouse::Rect> &draws = menu_mouse::glyphs();
            size_t draw = drawsBefore;
            bool lastIcon = false;
            int part = 0;
            std::string word;
            const auto flush = [&]() {
                while (!word.empty() && word.back() == ' ')
                    word.pop_back();
                if (!word.empty() && d.count > 0 && part < options_overlay::LineHint::kParts)
                {
                    d.text[d.count - 1][part] = word;
                    d.art[d.count - 1][part++].clear();
                }
                word.clear();
            };
            for (size_t i = newline + 1u; i < m.size(); ++i)
            {
                const uint16_t c = m[i];
                if (c >= 0x8000u)
                    continue;
                const size_t here = draw++;
                if (c <= 13u)
                {
                    if (!lastIcon) // a new hint
                    {
                        flush();
                        if (d.count == 2 || here >= draws.size())
                            return false;
                        options_overlay::LineHint &h = d.hints[d.count];
                        h.x = draws[here].x0;
                        h.y = 0.5f * (draws[here].y0 + draws[here].y1);
                        for (int p = 0; p < options_overlay::LineHint::kParts; ++p)
                            d.text[d.count][p].clear(), d.art[d.count][p].clear();
                        ++d.count;
                        part = 0;
                    }
                    lastIcon = true;
                    if (part < options_overlay::LineHint::kParts)
                    {
                        d.art[d.count - 1][part] = button_prompts::menuIconArt(c);
                        d.text[d.count - 1][part++].clear();
                    }
                    continue;
                }
                lastIcon = false;
                if (const char ch = drChar(c); ch && !(ch == ' ' && word.empty()))
                    word.push_back(ch);
            }
            flush();
            if (draw != draws.size() || d.count == 0)
                return false; // the draws don't match the text: leave the game's
            // 0x101B's hints, in its order: "BEGIN RACE" is the game's OK (28), "CANCEL" its cancel (29) (by place, not by
            // icon: the menu styles reword the icons, menu_buttons.h). Any other text: not clickable.
            const bool bet = id == 0x101Bu && d.count == 2;
            d.press[0] = bet ? kCmdOk : 0u;
            d.press[1] = bet ? kCmdOk << 1 : 0u;
            for (int h = 0; h < d.count; ++h)
            {
                options_overlay::LineHint &hint = d.hints[h];
                hint.count = 0;
                for (int p = 0; p < options_overlay::LineHint::kParts; ++p)
                {
                    if (!d.art[h][p].empty())
                        hint.parts[hint.count++] = {d.art[h][p].c_str(), nullptr};
                    else if (!d.text[h][p].empty())
                        hint.parts[hint.count++] = {nullptr, d.text[h][p].c_str()};
                }
                hint.lit = h == d.lit;
            }
            return true;
        }

        void drTrigger(uint64_t bits)
        {
            const uint64_t none = 0u;
            std::memcpy(at(kTrg), &bits, sizeof(bits));
            std::memcpy(at(kRep), &none, sizeof(none));
        }

        // The pick: the five rows, the cursor walked there (the shorter way round), a click OK there.
        void drPick(uint8_t *rdram, uint32_t self)
        {
            const uint32_t ui = self + kDrUi;
            uint32_t watched[kDrRows * 5];
            int w = 0;
            menu_mouse::Rect rects[kDrRows];
            int places[kDrRows], n = 0;
            for (int r = 0; r < kDrRows; ++r)
            {
                const int works[5] = {5 - r, 9 + r, 14 + 3 * r, 15 + 3 * r, 16 + 3 * r};
                for (const int k : works)
                    if (const uint32_t e = pkWorkEntry(ui, k))
                        watched[w++] = e;
                if (pkGroupRect(ui, works, 5, rects[n]))
                    places[n++] = r;
            }
            menu_mouse::watch(watched, w);
            bool clicks[kDrRows];
            std::fill(std::begin(clicks), std::end(clicks), true); // the walk's own OK there (Poker's way)
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (!h.active)
            {
                g_drTarget = -1, g_drOkThere = false;
                return;
            }
            if (h.item >= 0 && h.pointing && h.moved)
                g_drTarget = places[h.item];
            if (h.item >= 0 && h.click)
                g_drTarget = places[h.item], g_drOkThere = true;
            if (g_drTarget < 0)
                return;
            const int now = static_cast<int32_t>(rd32(self + kDrCursor));
            if (g_drTarget == now)
            {
                g_drTarget = -1;
                if (std::exchange(g_drOkThere, false))
                    pkPress(0u, true);
                return;
            }
            pkPress(((g_drTarget - now + kDrRows) % kDrRows) <= 2 ? (1ull << 25) : (1ull << 24), false);
        }

        // The bottom text's second line off this frame (the game's hints; ours in their place).
        void drHideLineTwo(uint32_t ui)
        {
            for (const int k : {kDrText, kDrShadow})
                if (const uint32_t e = pkWorkEntry(ui, k))
                    hud::hideDrawsFrom(g_ram, e, rdf(e + ent::kDrawY) + kDrLineTwo);
        }
        // The bet: the arrows (a click one step, held a step every 80 ms after 400 ms) and our hints; input: the bet
        // takes the pad (sub-step 4; 5 is its fade out, ours still drawn).
        void drBetInput(uint8_t *rdram, uint32_t ui)
        {
            DrHints &d = g_dr;
            const int arrows[2] = {kDrUp, kDrDown};
            menu_mouse::Rect rects[4];
            int what[4], n = 0; // 0 / 1 the arrows, 2 / 3 the hints
            uint32_t watched[2];
            int w = 0;
            for (int a = 0; a < 2; ++a)
                if (const uint32_t e = pkWorkEntry(ui, arrows[a]))
                    watched[w++] = e;
            menu_mouse::watch(watched, w);
            for (int a = 0; a < 2; ++a)
                if (pkGroupRect(ui, &arrows[a], 1, rects[n]))
                    what[n++] = a;
            for (int i = 0; i < static_cast<int>(d.where.size()) && i < 2; ++i)
                if (d.press[i] != 0u && overlayItemsRect(rdram, d.where[static_cast<size_t>(i)], rects[n]))
                    what[n++] = 2 + i;
            bool clicks[4];
            std::fill(std::begin(clicks), std::end(clicks), true);
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            const int pointed = h.active && h.pointing && h.item >= 0 ? what[h.item] : -1;
            d.lit = pointed >= 2 ? pointed - 2 : -1;
            if (!h.active)
            {
                g_drArrow = -1;
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (h.click && pointed >= 2)
            {
                g_drArrow = -1;
                drTrigger(d.press[pointed - 2]);
                return;
            }
            if (h.click && pointed >= 0)
            {
                g_drArrow = pointed;
                g_drArrowNext = now + std::chrono::milliseconds(400);
                pkPress(pointed == 0 ? (1ull << 24) : (1ull << 25), false);
                return;
            }
            if (g_drArrow >= 0 && (!h.leftDown || pointed != g_drArrow))
                g_drArrow = -1;
            if (g_drArrow >= 0 && now >= g_drArrowNext)
            {
                g_drArrowNext = now + std::chrono::milliseconds(80);
                pkPress(g_drArrow == 0 ? (1ull << 24) : (1ull << 25), false);
            }
        }
        void drBet(uint8_t *rdram, uint32_t self, bool input)
        {
            const uint32_t ui = self + kDrUi;
            DrHints &d = g_dr;
            const uint32_t text = pkWorkEntry(ui, kDrText);
            if (text)
                menu_mouse::glyphsWatch(text);
            ++d.frames;
            if (input)
                drBetInput(rdram, ui); // the hints' places from the last send; their light goes out with this one
            else
                d.lit = -1, g_drArrow = -1;
            const bool built = text && drHintsBuild(text);
            if (built && !(test_mode::recording() || test_mode::replayFrame() != test_mode::kReplayIdle))
            {
                std::vector<std::pair<int, int>> where;
                if (options_screen::showLineHints(d.hints, d.count, static_cast<float>(rd32(0x003C1180u)), where))
                    d.where = std::move(where);
                else
                    d.where.clear();
            }
            else
                d.where.clear();
            // The game's second line off while ours are up (and the first frames, before its draws were seen once).
            if (!d.where.empty() || d.frames <= 2)
                drHideLineTwo(ui);
        }

        // The race running: the OK button or the left button held is fast forward, its hint bottom right.
        void drRace(uint8_t *rdram)
        {
            const uint32_t language = rd32(game::GameWork::address(game::GameWork::kLanguage));
            const uint32_t debug = rd32(game::GameWork::address(game::GameWork::kDebugFlags));
            const uint32_t table = language != 0u || (debug & 0x800u) != 0u ? 0x3C3E50u : 0x3C3D50u; // menu_buttons.cpp
            const uint32_t held = rd32(game::GameWork::address(game::GameWork::kPadHeld)) & 0xFFFFu;
            const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
            const bool clickAnywhere[1] = {true};
            const menu_mouse::Hover h = menu_mouse::hover(rdram, &everywhere, 1, clickAnywhere);
            const bool fast = (held & rd32(table + 4u * 28u)) != 0u || (h.active && h.leftDown);
            if (fast)
                ps2x::timecontrol::holdFast(kFastForward);
            std::pair<int, int> where;
            options_screen::showCornerHint("Fast Forward", fast, where);
        }

        void onDogRace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, kDrUi + 0x60u + 0x7Cu * 45u))
                return;
            const uint32_t state = rd32(self + kDrState), step = rd32(self + kDrStep);
            if (!(state == 0u && step == 2u))
                g_drTarget = -1, g_drOkThere = false;
            if (!(state == 0u && (step == 4u || step == 5u)))
                g_dr.frames = 0, g_dr.where.clear(), g_dr.lit = -1, g_drArrow = -1;
            if (state == 0u && step == 2u)
            {
                drHideLineTwo(self + kDrUi); // the frame OK picks a dog draws the bet's text already
                drPick(rdram, self);
            }
            else if (state == 0u && (step == 4u || step == 5u))
                drBet(rdram, self, step == 4u);
            else if (state == 1u && step == 3u)
                drRace(rdram);
            else if (state == 2u)
            {
                const menu_mouse::Rect everywhere{-1e6f, -1e6f, 1e6f, 1e6f};
                menu_mouse::hover(rdram, &everywhere, 1); // the results: a click is OK (skip the count, leave)
            }
        }

        // The jukebox (K, Nov 30; claude/menu-mouse.md "Jukebox"): func_001F5F70, the screen's frame (hook type 1 of
        // D_003BF0E0, Entry_runHookAndDraw's own table; $a0 = the JukeBoxObj). Its mode (+0x01, D_003BF0F8): 0 the CD
        // row (0x1F60D8), 1 the song list (0x1F6208), 2 RETURN (0x1F6520). The CD at +0x0C (selectable when the word at
        // +0x10 + 4 * CD is set; L1 / R1 step to the previous / next selectable one), the song at +0x20 (0..5 the left
        // column, 6..11 the right), the song counts at 0x3BF0D0 (11, 12, 12, 12 in K's RAM). Its layout: the cIDBase at
        // +0x30 (entries from K's F6, Nov 30). In the list: up / down a song (off a column's end: RETURN), left / right
        // the other column, OK plays the song; at RETURN, OK or cancel leaves, up / down back to song 5 / 0; on the
        // CD row, down the first song, up RETURN. GameWork + 0x10 is 1 while the jukebox is loaded.
        constexpr uint32_t kJbLoaded = 0x007474A0u + 0x10u, kJbCounts = 0x003BF0D0u;
        constexpr uint32_t kJbType = 0x00u, kJbMode = 0x01u, kJbCd = 0x0Cu, kJbSlots = 0x10u, kJbSong = 0x20u, kJbIdBase = 0x30u;
        constexpr int kJbEntries = 56, kJbText = 42; // song i's title: entry 42 + i
        constexpr int kJbMedal[12] = {28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17}; // song i's number disc
        constexpr int kJbDisc[4] = {40, 39, 38, 37};                                     // CDs A..D
        constexpr int kJbL1 = 54, kJbR1 = 55, kJbReturnLit = 2;
        constexpr int kJbBar[2] = {4, 3}; // the cursor's bar, left / right column (drawn in the cursor's column only)
        // RETURN's plate is the screen's art (drawn as is: 4:3 and stretched alike, not narrowed in widescreen; K Nov 30);
        // only its lit plate (entry 2, as is too: hud_layout kAsIsEntries) is drawn, while it has the cursor. Unlit: its
        // 4:3 place (K's 4:3 screenshot).
        constexpr menu_mouse::Rect kJbReturn43{48.5f, 395.0f, 159.5f, 428.0f};
        constexpr uint64_t kJbUp = 1ull << 24, kJbDown = 1ull << 25, kJbOther = 1ull << 26; // other: the other column
        constexpr uint64_t kJbPrev = 1ull << 36, kJbNext = 1ull << 40;                       // the CD: L1 / R1
        constexpr int kJbTargetReturn = 12;
        int g_jbTarget = -1;  // a song 0..11 or RETURN (12) the pointer asked for
        bool g_jbOkThere = false;
        int g_jbCdTarget = -1; // a clicked CD

        // One step of the jukebox's own input this frame (its sound is the game's): a d-pad / CD bit, or OK alone.
        void jbPress(uint64_t repBits, bool ok, bool cancel = false)
        {
            uint64_t rep, trg;
            std::memcpy(&rep, at(kRep), sizeof(rep));
            std::memcpy(&trg, at(kTrg), sizeof(trg));
            if (ok || cancel)
                trg = ok ? kCmdOk : kCmdOk << 1, rep = 0u;
            else
            {
                rep = (rep & ~(kJbUp | kJbDown | kJbOther | (1ull << 27) | kJbPrev | kJbNext)) | repBits;
                trg &= ~(kCmdOk | (kCmdOk << 1)); // no OK / cancel on the way
            }
            std::memcpy(at(kRep), &rep, sizeof(rep));
            std::memcpy(at(kTrg), &trg, sizeof(trg));
        }
        // An entry's drawn extent (screen units) this frame.
        bool jbDrawn(uint32_t e, menu_mouse::Rect &out)
        {
            menu_mouse::Rect rel;
            if (!menu_mouse::drawn(e, rel, true))
                return false;
            const float dx = rdf(e + ent::kDrawX), dy = rdf(e + ent::kDrawY);
            if (!std::isfinite(dx) || !std::isfinite(dy))
                return false;
            out = {dx + rel.x0, dy + rel.y0, dx + rel.x1, dy + rel.y1};
            return true;
        }
        menu_mouse::Rect jbUnion(const menu_mouse::Rect &a, const menu_mouse::Rect &b)
        {
            return {std::fmin(a.x0, b.x0), std::fmin(a.y0, b.y0), std::fmax(a.x1, b.x1), std::fmax(a.y1, b.y1)};
        }
        void jbReset() { g_jbTarget = -1, g_jbOkThere = false, g_jbCdTarget = -1; }

        void onJukebox(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (!g_ram || !valid(self, 0x88u) || rd32(kJbLoaded) == 0u || *at(self + kJbType) != 1u)
                return jbReset();
            const uint32_t entries = rd32(self + kJbIdBase + idb::kEnt) & PS2_RAM_MASK;
            if (static_cast<int32_t>(rd32(self + kJbIdBase + idb::kEntNum)) < kJbEntries ||
                !valid(entries, ent::kSize * static_cast<uint32_t>(kJbEntries)))
                return jbReset();
            const auto entry = [entries](int i) { return entries + ent::kSize * static_cast<uint32_t>(i); };
            const uint32_t cdWord = rd32(self + kJbCd);
            const int cd = cdWord < 4u ? static_cast<int>(cdWord) : 0;
            const int songs = std::clamp(static_cast<int32_t>(rd32(kJbCounts + 4u * static_cast<uint32_t>(cd))), 0, 12);
            const uint8_t mode = *at(self + kJbMode);

            uint32_t watched[33];
            int w = 0;
            for (int i = 0; i < 12; ++i)
                watched[w++] = entry(kJbText + i), watched[w++] = entry(kJbMedal[i]);
            for (const int d : kJbDisc)
                watched[w++] = entry(d);
            watched[w++] = entry(kJbL1), watched[w++] = entry(kJbR1), watched[w++] = entry(kJbReturnLit);
            watched[w++] = entry(kJbBar[0]), watched[w++] = entry(kJbBar[1]);
            menu_mouse::watch(watched, w);

            // The songs: a row = its title and number disc, across its column's widest (the bar under them).
            menu_mouse::Rect rows[12], column[2];
            bool have[12] = {}, colHave[2] = {};
            for (int i = 0; i < songs; ++i)
            {
                menu_mouse::Rect t, m;
                const bool ht = jbDrawn(entry(kJbText + i), t), hm = jbDrawn(entry(kJbMedal[i]), m);
                if (!ht && !hm)
                    continue;
                rows[i] = ht && hm ? jbUnion(t, m) : ht ? t : m;
                have[i] = true;
                const int c = i / 6;
                column[c] = colHave[c] ? jbUnion(column[c], rows[i]) : rows[i];
                colHave[c] = true;
            }
            // Across the whole bar: the cursor's bar as last drawn in that column (its x stays; only its row moves).
            for (int c = 0; c < 2; ++c)
                if (menu_mouse::Rect rel; colHave[c] && menu_mouse::drawn(entry(kJbBar[c]), rel))
                    if (const float dx = rdf(entry(kJbBar[c]) + ent::kDrawX); std::isfinite(dx))
                        column[c].x0 = std::fmin(column[c].x0, dx + rel.x0), column[c].x1 = std::fmax(column[c].x1, dx + rel.x1);
            menu_mouse::Rect rects[19];
            int what[19], n = 0; // 0..11 a song, 12 RETURN, 20..23 a CD, 30 / 31 L1 / R1
            for (int i = 0; i < songs; ++i)
                if (have[i])
                {
                    const menu_mouse::Rect &c = column[i / 6];
                    rects[n] = {c.x0, rows[i].y0 - 4.0f, c.x1, rows[i].y1 + 4.0f}; // the gaps between the bars
                    what[n++] = i;
                }
            menu_mouse::Rect r;
            if (jbDrawn(entry(kJbReturnLit), r))
                rects[n] = r, what[n++] = kJbTargetReturn;
            else
                rects[n] = kJbReturn43, what[n++] = kJbTargetReturn;
            for (int d = 0; d < 4; ++d) // a CD the game won't select is no item (its click does nothing)
                if (rd32(self + kJbSlots + 4u * static_cast<uint32_t>(d)) != 0u && jbDrawn(entry(kJbDisc[d]), r))
                    rects[n] = r, what[n++] = 20 + d;
            if (jbDrawn(entry(kJbL1), r))
                rects[n] = r, what[n++] = 30;
            if (jbDrawn(entry(kJbR1), r))
                rects[n] = r, what[n++] = 31;

            bool clicks[19];
            std::fill(std::begin(clicks), std::end(clicks), true); // every item acts here (no OK held on any)
            const menu_mouse::Hover h = menu_mouse::hover(rdram, rects, n, clicks);
            if (!h.active)
                return jbReset();
            const int pointed = h.item >= 0 ? what[h.item] : -1;
            if (h.click && (pointed == 30 || pointed == 31))
            {
                jbReset();
                jbPress(pointed == 30 ? kJbPrev : kJbNext, false); // one step, as the button
                return;
            }
            if (h.click && pointed >= 20 && pointed < 24)
                g_jbCdTarget = pointed - 20, g_jbTarget = -1, g_jbOkThere = false;
            else if (pointed >= 0 && pointed <= kJbTargetReturn && (h.click || (h.pointing && h.moved)))
            {
                g_jbTarget = pointed, g_jbCdTarget = -1;
                g_jbOkThere = h.click;
            }

            if (g_jbCdTarget >= 0)
            {
                if (g_jbCdTarget != cd && rd32(self + kJbSlots + 4u * static_cast<uint32_t>(g_jbCdTarget)) != 0u)
                {
                    jbPress(kJbNext, false); // R1 walks round the selectable CDs to it
                    return;
                }
                g_jbCdTarget = -1;
            }
            if (g_jbTarget == kJbTargetReturn)
            {
                if (mode == 2u)
                {
                    g_jbTarget = -1;
                    if (std::exchange(g_jbOkThere, false))
                        jbPress(0u, true); // leaves
                    return;
                }
                // The CD row: up is RETURN; the list: the game's cancel (straight to RETURN, K Nov 30: walking up the
                // column first showed every song on the way).
                if (mode == 1u)
                    jbPress(0u, false, true);
                else
                    jbPress(kJbUp, false);
                return;
            }
            if (g_jbTarget < 0)
                return;
            if (g_jbTarget >= songs)
                return jbReset();
            if (mode != 1u)
            {
                jbPress(kJbDown, false); // the CD row or RETURN: down is the list's first song
                return;
            }
            const int now = static_cast<int32_t>(rd32(self + kJbSong));
            if (now == g_jbTarget)
            {
                g_jbTarget = -1;
                if (std::exchange(g_jbOkThere, false))
                    jbPress(0u, true); // plays it
                return;
            }
            // Straight to the song (K, Nov 30: pointing at song 6 walked through every song above it): the cursor put on
            // its neighbour in its column, then one step of the game's own onto it (its sound; a move in the list only
            // writes +0x20, 0x1F6208). A column's first song is reached from below, the others from above.
            const bool first = g_jbTarget == 0 || g_jbTarget == 6;
            const int32_t from = first ? g_jbTarget + 1 : g_jbTarget - 1;
            if (now != from)
                std::memcpy(at(self + kJbSong), &from, sizeof(from));
            jbPress(first ? kJbUp : kJbDown, false);
        }
    }

    namespace
    {
        // cIDBase_move (0x2AAA40, $a0 = the layout): the light on its screen's own layout, or the shop's marker back.
        void onLayoutMove(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            if (!g_ram)
                return;
            const uint32_t layout = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            // The Techniques screen (sub screen kind 1, its layout the screen at +0x310) from its first frame: its move
            // runs only once it is in, and until then the game's own hints showed (K, Nov 29: a flash before ours).
            const uint32_t subScr = rd32(game::SubScr::kPointer) & PS2_RAM_MASK;
            if (valid(subScr, 0x1000u) && static_cast<int32_t>(rd32(subScr + game::SubScr::kKind)) == 1 && layout == subScr + 0x310u)
            {
                techHintsCollect(layout);
                techHintsSend(g_ram);
            }
            techHintsHide(layout);
            if (titleLightAt(layout))
                return;
            if (g_hidden.entry && layout == g_hidden.layout)
                unhide(); // put back first: the light below hides it again while it stays
            if (g_light.fn && layout == g_light.self && g_observeCalls - g_light.stamp <= 2u)
            {
                g_light.fn(g_light.self, g_light.value);
                return;
            }
            if (g_markerShop && layout == g_markerShop)
            {
                const int tab = static_cast<int8_t>(*at(layout + 0x1B4u));
                shopMarkerAt(layout, tab);
                g_markerShop = 0u;
            }
        }
        // func_001FC170 (a move into a roulette slot): from the roulette setup's list OK (0x16265C, returns to 0x162664).
        void onSlotSet(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            if (GPR_U32(ctx, 31) == 0x00162664u)
                g_reelAssigned = true;
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_ram = runtime.memory().getRDRAM();
        // Entry observers, not replacements: a later observer of the same move (buck_breaker's, on the Techniques
        // screen's 0x16DF38) still runs, after these; a replace() here had left it out.
        for (int n = 0; n < kScreenCount; ++n)
        {
            const uint32_t move = kScreens[n].move;
            bool first = true;
            for (int i = 0; i < n; ++i)
                first = first && kScreens[i].move != move;
            if (!first)
                continue; // observed with an earlier screen
            if (FunctionHooks::instance().observeEntry(move, std::string(kScreens[n].name) + " move (menu mouse)",
                                                      [move](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) { observe(move, rdram, ctx, rt); }))
                KM_INFO(Input, "menu mouse: " << kScreens[n].name << " observed");
            else
                KM_WARN(Input, "menu mouse: " << kScreens[n].name << " move 0x" << std::hex << move << " not observed");
        }
        if (!FunctionHooks::instance().observeEntry(0x002AAA40u, "cIDBase_move (menu mouse lights)", &onLayoutMove))
            KM_WARN(Input, "menu mouse: cIDBase_move not observed (no lights on pointed click items)");
        if (!FunctionHooks::instance().observeEntry(0x001D1208u, "BlackJack_Main (menu mouse)", &onBlackjack))
            KM_WARN(Input, "menu mouse: BlackJack_Main not observed (no mouse at the Blackjack table)");
        if (!FunctionHooks::instance().observeEntry(0x001D7378u, "Poker_Main (menu mouse)", &onPoker))
            KM_WARN(Input, "menu mouse: Poker_Main not observed (no mouse at the Poker table)");
        if (!FunctionHooks::instance().observeEntry(0x001E4D48u, "Slot2_update (menu mouse)", &onSlot2))
            KM_WARN(Input, "menu mouse: Slot2_update not observed (no mouse at slot machine 2)");
        if (!FunctionHooks::instance().observeEntry(0x001EA1A8u, "dog race dispatch (menu mouse, fast forward)", &onDogRace))
            KM_WARN(Input, "menu mouse: the dog race's dispatch not observed (no mouse or fast forward at the dog race)");
        if (!FunctionHooks::instance().observeEntry(0x001F5F70u, "jukebox frame (menu mouse)", &onJukebox))
            KM_WARN(Input, "menu mouse: the jukebox's frame not observed (no mouse at the jukebox)");
        if (!FunctionHooks::instance().observeEntry(0x001FC170u, "roulette slot set (menu mouse: list first)", &onSlotSet))
            KM_WARN(Input, "menu mouse: func_001FC170 not observed (list first stays open after a move goes in)");
        // Room-DLL screens (recomp/modules/*.toml hooks, flag menu_mouse: always on; the hooks do nothing while a case
        // records or replays, menu_mouse::hover).
        // Dialog boxes (cMessageWin): the window's draw, the font's draws and option markers, the three input states.
        const std::pair<uint32_t, EntryObserver> dialog[] = {
            {0x002B1C80u, &onDialogDraw}, {0x002AF728u, &onFontDraw},     {0x002B00A0u, &onFontMarker},
            {0x002B3D70u, &onDialogWait}, {0x002B3EC8u, &onDialogRow},    {0x002B4028u, &onDialogColumn}};
        for (const auto &[address, fn] : dialog)
            if (!FunctionHooks::instance().observeEntry(address, "dialog box (menu mouse)", fn))
                KM_WARN(Input, "menu mouse: dialog function 0x" << std::hex << address << " not observed");
        ps2xRegisterHostHook("km_menu_title_press", &onTitlePress);
        ps2xRegisterHostHook("km_menu_title_modes", &onTitleModes);
        ps2xRegisterHostHook("km_menu_title_difficulty", &onTitleDifficulty);
        ps2xRegisterHostHook("km_menu_mc_list", &onMcList);
        ps2xRegisterHostHook("km_menu_mc_choice", &onMcChoice);
        ps2xRegisterHostHook("km_menu_mc_done", &onMcDone);
        ps2xSetPatchFlag("menu_mouse", true);
    }
}
