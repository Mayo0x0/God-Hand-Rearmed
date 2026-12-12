#pragma once

#include "ps2_runtime.h"
#include "ps2x/iop/iop_pad.h"

namespace kamite::coop
{
    // Local co-op prototype (KAMITE_COOP=1): a second Gene on controller 2. Before runtime.run().
    void install(PS2Runtime &runtime);
    // Game frame start (frame_patches.cpp): player 2 left with a room, test jumps (KAMITE_COOP_TEST_JUMP).
    void onFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // The shared camera's distance factor (1 = the game's; more as the two players separate). Game thread.
    float cameraZoom();
    // Player 2's Gene (guest address), 0 = none. Game thread.
    uint32_t player2Object();
    // Test (test control's down): this enemy counts as down (+0x3AC bit 4) when each player's move asks; 0: none.
    void testHoldDown(uint32_t enemy);
    void testEnemiesOnP2(bool on);
    void testPlace(int player, float x, float z, float yaw); // test: that Gene put there (yaw >= 1e8: as he faces) // test: every enemy goes for player 2 while he is up
    void testCloseUp(int player, uint32_t frames); // test: the game's close-up camera on that player for the frames
    // Player 1's Gene, also while player 2 leads (his roulette: GameWork's player is P2 then). Game thread.
    uint32_t player1Object();
    // Extra camera pitch (radians, more = from higher) for the overview mode. Game thread.
    float cameraPitchAdd();
    // True while player 2's health bar is drawn (the second pass of cCockPlBar trans): hud_layout shifts its quads.
    bool hudP2Pass();
    // Player 2's gold counter: the money widget drawn a second time (hud_layout moves it under player 1's).
    bool moneyP2Pass();
    // Both gold counters smaller (scale about (ax, ay), P1's top-right corner), P2's moved down by dy. False: as drawn.
    bool moneyLayout(float &ax, float &ay, float &scale, float &dy);
    // P1's counter's extent as the game draws it (ignored in P2's pass).
    void noteMoneyExtent(float x0, float x1, float y0, float y1);
    // The counter's measured text width (hud_layout moneyText), for the log.
    void noteMoneyWidth(float width);
    // Both health bars side by side (hud_layout, every player-bar vertex): scale about (ax, ay), then dx to the right
    // for player 2's pass. False when there is no player 2 (or no extent seen yet): draw as the game does.
    bool barLayout(bool p2, float &ax, float &ay, float &scale, float &dx);
    // The extent of player 1's bar as the game draws it (screen units of hud_layout, before barLayout).
    void noteBarExtent(float x0, float x1, float y0, float y1);
    // Test driver for controller 2 (KAMITE_COOP_TEST_P2=1, headless runs): called by test_mode's pad tap for port 2
    // (IOP thread); walks forward and punches in a 2 s loop. Does nothing otherwise.
    void testPad2(ps2x::iop::PadInputState &state);
}
