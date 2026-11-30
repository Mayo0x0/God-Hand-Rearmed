// Mouse in the game's own menus: the game side (menu_mouse.h; K, Nov 28, claude/menu-mouse.md).
#include "kamite/menu_mouse.h"

#include "kamite/log.h"
#include "kamite/paths.h"
#include "kamite/test_mode.h"
#include "ps2_host_cursor.h"
#include "ps2_host_input.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/ps2_memory.h" // PS2_RAM_MASK

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>

namespace kamite::menu_mouse
{
    namespace
    {
        constexpr uint32_t kScreenWidth = 0x3C1180u; // the game's 2D width (512; hud_layout.cpp)
        constexpr float kScreenHeight = 448.0f;       // the game's 2D height (NTSC)
        // K's hand (cursor_hand.png, 474 x 556): the hot spot at the index fingertip ~(80, 8) (K, Nov 28), drawn this
        // share of the picture's height (~79 px at 1440).
        constexpr float kHotU = 80.0f / 474.0f, kHotV = 8.0f / 556.0f, kHeight = 0.055f;

        uint32_t g_lastMoves = 0u, g_lastPresses = 0u;
        std::chrono::steady_clock::time_point g_lastMenuHover{}; // hover's last call (hoverIfIdle's own calls aside)
        bool g_inFallback = false;
        int32_t g_lastWheel = 0;
        bool g_warnedRect = false;

        // The watched entries (watch / onDraw / drawn), relative to each one's draw position.
        struct Watched
        {
            uint32_t entry = 0u;
            Rect now, last;          // this frame's draws, the last frame's with any
            bool nowValid = false, lastValid = false;
            uint32_t lastCall = 0u;  // the watch() call its last drawn extent was taken at
        };
        uint32_t g_watchCalls = 0u;
        constexpr int kWatchMax = 40; // the jukebox watches 33 (Nov 30)
        Watched g_watched[kWatchMax];
        int g_watchCount = 0;

        bool caseRun()
        {
            return test_mode::recording() || test_mode::replayFrame() != test_mode::kReplayIdle;
        }

        float screenWidth(const uint8_t *rdram)
        {
            int32_t width;
            std::memcpy(&width, rdram + (kScreenWidth & PS2_RAM_MASK), sizeof(width));
            return width > 0 && width < 4096 ? static_cast<float>(width) : 640.0f;
        }
    }

    void install()
    {
        const std::filesystem::path file = paths::resources() / "images" / "cursor_hand.png";
        std::error_code error;
        if (!std::filesystem::is_regular_file(file, error))
        {
            KM_LOG(log::Category::Input, log::Level::Warn, "[menu mouse] no pointer image at " << file.string()
                                                                    << ": the OS arrow stays");
            return;
        }
        const std::u8string path = file.u8string();
        ps2_host_cursor::setImage(std::string(path.begin(), path.end()), kHotU, kHotV, kHeight);
    }

    Hover hover(const uint8_t *rdram, const Rect *items, int count, const bool *clicks, const Rect *wheelZone)
    {
        if (caseRun())
            return {};
        if (!g_inFallback)
            g_lastMenuHover = std::chrono::steady_clock::now();
        const ps2_host_input::MenuPointer pointer = ps2_host_input::menuPointer();
        const bool moved = pointer.moves != g_lastMoves;
        const bool pressed = pointer.presses != g_lastPresses;
        const int32_t wheel = pointer.wheel - g_lastWheel;
        g_lastMoves = pointer.moves;
        g_lastPresses = pointer.presses;
        g_lastWheel = pointer.wheel;
        float rect[4];
        if (!GSPcsx2Backend::PresentRect(rect))
        {
            if (!g_warnedRect)
            {
                g_warnedRect = true;
                KM_LOG(log::Category::Input, log::Level::Warn, "[menu mouse] the GS gives no picture rectangle: no hover");
            }
            ps2_host_input::setMenuPointer(false);
            return {};
        }
        // Window pixels -> the game's 2D through the rectangle the picture is shown in (4:3 with bars, or stretched:
        // either way the menu's 2D spans the whole picture).
        const float x = (pointer.x - rect[0]) / (rect[2] - rect[0]) * screenWidth(rdram);
        const float y = (pointer.y - rect[1]) / (rect[3] - rect[1]) * kScreenHeight;
        Hover hover;
        hover.x = x, hover.y = y;
        hover.active = pointer.active, hover.leftDown = pointer.leftDown;
        for (int i = 0; items && i < count; ++i)
            if (x >= items[i].x0 && x < items[i].x1 && y >= items[i].y0 && y < items[i].y1)
            {
                hover.item = i;
                break;
            }
        const bool clickItem = hover.item >= 0 && clicks && clicks[hover.item];
        hover.take = pointer.active && !pointer.held && hover.item >= 0 && !clickItem && (moved || pointer.leftDown);
        hover.click = pointer.active && clickItem && pressed;
        // Pointing (a click item's light and sound) changes no cursor, so the wheel's hold does not wait it (K, Nov 28: the
        // sound came late; after the wheel it waited for the rest and a move).
        hover.pointing = pointer.active && pointer.shown && hover.item >= 0;
        hover.moved = pointer.active && !pointer.held && moved;
        const bool inZone = wheelZone && x >= wheelZone->x0 && x < wheelZone->x1 && y >= wheelZone->y0 && y < wheelZone->y1;
        hover.wheel = pointer.active && inZone ? wheel : 0;
        ps2_host_input::setMenuPointer(pointer.active && hover.item >= 0, !clickItem, pointer.active && inZone);
        return hover;
    }

    Hover hoverIfIdle(const uint8_t *rdram, const Rect *items, int count)
    {
        if (std::chrono::steady_clock::now() - g_lastMenuHover < std::chrono::milliseconds(100))
            return {};
        g_inFallback = true;
        const Hover h = hover(rdram, items, count);
        g_inFallback = false;
        return h;
    }

    bool fromWindow(const uint8_t *rdram, const float window[4], Rect &out)
    {
        float rect[4];
        if (!GSPcsx2Backend::PresentRect(rect) || rect[2] - rect[0] < 1.0f || rect[3] - rect[1] < 1.0f)
            return false;
        const float sx = screenWidth(rdram) / (rect[2] - rect[0]), sy = kScreenHeight / (rect[3] - rect[1]);
        out = {(window[0] - rect[0]) * sx, (window[1] - rect[1]) * sy, (window[2] - rect[0]) * sx, (window[3] - rect[1]) * sy};
        return true;
    }

    Rect fromPicture(const uint8_t *rdram, float x0, float y0, float x1, float y1)
    {
        const float w = screenWidth(rdram);
        return Rect{x0 * w, y0 * kScreenHeight, x1 * w, y1 * kScreenHeight};
    }

    void watch(const uint32_t *entries, int count)
    {
        ++g_watchCalls;
        count = std::clamp(count, 0, kWatchMax);
        Watched kept[kWatchMax];
        for (int i = 0; i < count; ++i)
        {
            kept[i].entry = entries[i];
            for (int j = 0; j < g_watchCount; ++j)
                if (g_watched[j].entry == entries[i])
                {
                    kept[i] = g_watched[j];
                    break;
                }
            // The draws since the last call become the entry's last drawn extent (none: the one before stays).
            if (kept[i].nowValid)
            {
                kept[i].last = kept[i].now;
                kept[i].lastValid = true;
                kept[i].lastCall = g_watchCalls;
                kept[i].nowValid = false;
            }
        }
        for (int i = 0; i < count; ++i)
            g_watched[i] = kept[i];
        g_watchCount = count;
    }

    namespace
    {
        uint32_t g_glyphEntry = 0u;
        std::vector<Rect> g_glyphNow, g_glyphLast;
    }
    void glyphsWatch(uint32_t entry)
    {
        if (entry != g_glyphEntry)
            g_glyphLast.clear();
        else if (!g_glyphNow.empty())
            g_glyphLast = g_glyphNow;
        g_glyphNow.clear();
        g_glyphEntry = entry;
    }
    const std::vector<Rect> &glyphs() { return g_glyphLast; }

    void onDraw(const uint8_t *rdram, uint32_t entry, float x0, float x1, float y0, float y1)
    {
        if (entry != 0u && entry == g_glyphEntry && g_glyphNow.size() < 128u)
            g_glyphNow.push_back(Rect{x0, y0, x1, y1});
        for (int i = 0; i < g_watchCount; ++i)
        {
            Watched &w = g_watched[i];
            if (w.entry == 0u || w.entry != entry)
                continue;
            float dx, dy;
            std::memcpy(&dx, rdram + ((entry + 0x50u) & PS2_RAM_MASK), sizeof(dx)); // IDBaseEnt kDrawX / kDrawY
            std::memcpy(&dy, rdram + ((entry + 0x54u) & PS2_RAM_MASK), sizeof(dy));
            if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(x0) || !std::isfinite(x1) || !std::isfinite(y0) ||
                !std::isfinite(y1))
                return;
            const Rect r{x0 - dx, y0 - dy, x1 - dx, y1 - dy};
            if (!w.nowValid)
            {
                w.now = r;
                w.nowValid = true;
                return;
            }
            w.now.x0 = std::fmin(w.now.x0, r.x0);
            w.now.y0 = std::fmin(w.now.y0, r.y0);
            w.now.x1 = std::fmax(w.now.x1, r.x1);
            w.now.y1 = std::fmax(w.now.y1, r.y1);
            return;
        }
    }

    namespace
    {
        // The font's draws of up to four message windows (fontBegin's key), each option's glyph extent and the marker.
        struct FontSet
        {
            uint32_t key = 0u, stamp = 0u;
            Rect option[kFontMaxOptions];
            bool has[kFontMaxOptions] = {};
            Rect marker;
            int markerOption = -1;
        };
        FontSet g_fontSets[4];
        FontSet *g_fontNow = nullptr; // collecting into (nullptr: not)
        int g_fontOption = -1;
        uint32_t g_fontStamps = 0u;

        void unite(Rect &r, bool &has, float x0, float x1, float y0, float y1)
        {
            if (!has)
                r = {x0, y0, x1, y1};
            else
                r = {std::fmin(r.x0, x0), std::fmin(r.y0, y0), std::fmax(r.x1, x1), std::fmax(r.y1, y1)};
            has = true;
        }
    }

    void fontBegin(uint32_t key)
    {
        FontSet *slot = &g_fontSets[0];
        for (FontSet &s : g_fontSets)
            if (s.key == key)
            {
                slot = &s;
                break;
            }
            else if (s.stamp < slot->stamp)
                slot = &s;
        *slot = {};
        slot->key = key;
        slot->stamp = ++g_fontStamps;
        g_fontNow = slot;
        g_fontOption = -1;
    }

    void fontPass() { g_fontOption = -1; }

    void fontOption(int option) { g_fontOption = g_fontNow && option >= 0 && option < kFontMaxOptions ? option : -1; }

    void fontEnd()
    {
        g_fontNow = nullptr;
        g_fontOption = -1;
    }

    void onFont(uint32_t caller, float x0, float x1, float y0, float y1)
    {
        if (!g_fontNow || g_fontOption < 0 || !std::isfinite(x0) || !std::isfinite(x1) || !std::isfinite(y0) || !std::isfinite(y1))
            return;
        if (caller == kFontGlyphCaller)
            unite(g_fontNow->option[g_fontOption], g_fontNow->has[g_fontOption], x0, x1, y0, y1);
        else if (caller == kFontMarkerCaller)
        {
            bool has = g_fontNow->markerOption == g_fontOption;
            unite(g_fontNow->marker, has, x0, x1, y0, y1);
            g_fontNow->markerOption = g_fontOption;
        }
    }

    int fontOptions(uint32_t key, Rect *out, bool *present, int max)
    {
        const FontSet *set = nullptr;
        for (const FontSet &s : g_fontSets)
            if (s.key == key && key != 0u)
                set = &s;
        if (!set)
            return 0;
        const int n = std::min(max, kFontMaxOptions);
        const int m = set->markerOption;
        const bool marker = m >= 0 && m < kFontMaxOptions && set->has[m];
        for (int i = 0; i < n; ++i)
        {
            present[i] = set->has[i];
            if (!present[i])
                continue;
            out[i] = set->option[i];
            if (marker) // the marker's place beside this option, as it sits beside the selected one
            {
                const float dx = set->option[i].x0 - set->option[m].x0, dy = set->option[i].y0 - set->option[m].y0;
                out[i] = {std::fmin(out[i].x0, set->marker.x0 + dx), std::fmin(out[i].y0, set->marker.y0 + dy),
                          std::fmax(out[i].x1, set->marker.x1 + dx), std::fmax(out[i].y1, set->marker.y1 + dy)};
            }
        }
        return n;
    }

    bool drawn(uint32_t entry, Rect &relative, bool now)
    {
        for (int i = 0; i < g_watchCount; ++i)
            if (g_watched[i].entry == entry && g_watched[i].lastValid && (!now || g_watchCalls - g_watched[i].lastCall <= 2u))
            {
                const Rect &r = g_watched[i].last;
                if (r.x1 - r.x0 < 1.0f || r.y1 - r.y0 < 1.0f)
                    return false;
                relative = r;
                return true;
            }
        return false;
    }
}
