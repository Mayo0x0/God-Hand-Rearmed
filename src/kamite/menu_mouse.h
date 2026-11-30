#pragma once

#include <cstdint>
#include <vector>

// Mouse in the game's own menus (K, Nov 28; claude/menu-mouse.md). The menu keeps its own cursor: hovering an item
// moves the game's cursor there (its own highlight and move sound), a left click begun over an item is the OK button,
// a right click the cancel button, the wheel steps the d-pad. The input side (clicks, wheel) is ps2_host_input's
// setMenuPointer and the pointer itself K's hand (ps2_host_cursor, everywhere); this is the game side: where the
// pointer is in the game's 2D and which item it is over. Each menu keeps its own table of item rectangles (a menu
// rebuilt natively later swaps only its table). Off while a test case records or replays (the mouse is not in a case).
namespace kamite::menu_mouse
{
    // A rectangle in the game's 2D: x 0..the screen width (0x3C1180, 512), y 0..448.
    struct Rect
    {
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    };

    // main.cpp, once, before the launcher: K's hand as the window's pointer (resources/images/cursor_hand.png).
    void install();

    struct Hover
    {
        int item = -1;     // the item under the pointer, -1 = none
        bool take = false; // the menu should make it its cursor now (the mouse moved, or the left button is down; not
                           // while the wheel holds the pointer, ps2_host_input's MenuPointer::held)
        bool click = false; // a click item (clicks[item]) was clicked since the last call: the menu acts on it now
        bool pointing = false; // the pointer is on the item and shown (the menu may light a click item; held or not)
        bool moved = false;    // the mouse moved since the last call (not while the wheel holds the pointer): a menu
                               // that moves its cursor itself on hover (the OPTIONS screen's click items) takes it now
        int wheel = 0;         // wheel notches in wheelZone since the last call (+ up, - down): the menu scrolls itself
        float x = 0.0f, y = 0.0f; // the pointer in the game's 2D
        bool active = false, leftDown = false; // ps2_host_input::menuPointer's
    };
    // A menu's move, each time it runs (game thread), with its items: once a frame with all of them (the mouse's moves
    // and clicks are counted from the last call). clicks (optional, count entries): items that are no cursor place but
    // a button of the menu's own (a scroll arrow, a tab while a list is open): hovering them takes nothing, their left
    // click holds no OK button and comes back as click. wheelZone (optional): where the menu scrolls with the wheel
    // itself (a list the menu's cursor is not in): there the notches step no d-pad and come back as wheel. Keeps the
    // input side's mouse on for ~100 ms.
    Hover hover(const uint8_t *rdram, const Rect *items, int count, const bool *clicks = nullptr, const Rect *wheelZone = nullptr);
    // hover, unless a menu called hover in the last 100 ms (a fallback that never takes the pointer from a menu up at
    // the same time, whichever runs first in a frame): the dialog boxes' click-anywhere outside their own states.
    Hover hoverIfIdle(const uint8_t *rdram, const Rect *items, int count);

    // A rectangle in window pixels (the port's own screen items: GSPcsx2Backend::ScreenItemRect) in the game's 2D, as
    // hover maps the pointer. False before the GS has presented.
    bool fromWindow(const uint8_t *rdram, const float window[4], Rect &out);
    // A rectangle in fractions of the picture (0..1 across and down: the port's own screen items' x / y) in the game's
    // 2D, as hover maps the pointer.
    Rect fromPicture(const uint8_t *rdram, float x0, float y0, float x1, float y1);

    // Drawn entries' extents, for menus whose items are where the game draws them (game thread): watch(entries) names
    // up to 40 cIDBaseEnts each frame; hud_layout reports each 2D draw of them (onDraw, screen units); drawn(entry)
    // gives the extent of the last frame it was drawn in, relative to its draw position (+0x50 / +0x54). False until
    // it has been drawn; with now, false too unless it was drawn since the last two watch() calls (it is on screen: an
    // entry's no-draw flag is no guide, some drawn entries carry it).
    void watch(const uint32_t *entries, int count);
    void onDraw(const uint8_t *rdram, uint32_t entry, float x0, float x1, float y0, float y1);
    bool drawn(uint32_t entry, Rect &relative, bool now = false);
    // One text entry's glyphs one by one (game thread; the Techniques screen's Style row): glyphsWatch(entry) each
    // frame names it (and ends the frame before); glyphs() gives the last whole frame's draws in order, absolute (the
    // font draws every character, spaces too: one per character of the text, colour codes aside).
    void glyphsWatch(uint32_t entry);
    const std::vector<Rect> &glyphs();

    // A message window's choices, where the font draws them (game thread; menu_screens.cpp's dialog boxes): fontBegin(key)
    // as the window's draw starts (its options' extents start over), fontPass() as each of its font draws starts,
    // fontOption(n) at each option's marker code (the glyphs after it are option n's), fontEnd() when another draw takes
    // the font. hud_layout reports every 2D draw's final extent (onFont: the font's glyphs, caller kFontGlyphCaller, and
    // the selected option's marker, kFontMarkerCaller). fontOptions(key): each option's glyphs with the marker's place
    // beside them (the marker's offset from the selected option's glyphs, given every option), for the last draw of key.
    inline constexpr uint32_t kFontGlyphCaller = 0x002AFE50u;  // cMessDrawFont_draw's glyph call (func_002A53A8)
    inline constexpr uint32_t kFontMarkerCaller = 0x002B01F8u; // func_002B00A0's marker (Gp_draw_polyFT4)
    inline constexpr int kFontMaxOptions = 8;
    void fontBegin(uint32_t key);
    void fontPass();
    void fontOption(int option);
    void fontEnd();
    void onFont(uint32_t caller, float x0, float x1, float y0, float y1);
    int fontOptions(uint32_t key, Rect *out, bool *present, int max);
}
