#pragma once

// The test control port (dev-only): KAMITE_TEST_PORT=<port> opens a text port on 127.0.0.1 through which a script
// (tools/test_control/ghrctl.py) plays the pads, takes pictures of the screen and reads the game's state, one command
// a line, one answer a line. For testing co-op and netplay with two instances on one PC without anyone at the keys.
//
//   pad <1|2> <buttons|none> [lx=<-1..1>] [ly=..] [rx=..] [ry=..] [frames=<n>]   hold (frames=0: until the next pad)
//   release [1|2]                     back to the real controller
//   wait <frames>                     answers after that many game frames
//   shot <path>                       the GS image as a BMP (PCSX2's GS)
//   status                            frame, room, both players' positions, open screen, controls, netplay, notice
//   peek <hex address> <bytes>        guest memory as hex (at most 4096 bytes)
//   dump <file> <game frame>          all of RAM when GameWork's frame count reaches it (netplay: the same frame on both)
//   quit                              ends the game as closing its window does
//   weaken <game frame>               every enemy's hp to 1 at that game frame (netplay: the same frame on both), so
//                                     random play gets through bosses to a stage's end
//   clear <game frame>                every enemy but the one nearest player 1 to 0 hp (a quiet room for the down test)
//   down <game frame> [way]           the enemy nearest player 1 goes 1 m from the players' midpoint (way 0..3: quarter
//                                     turns from player 1's +0x104; 4..7: the same from player 1; 8: the midpoint) and counts as down
//                                     (+0x3AC bits 4 and 8: what the stomp offer asks) for 300 frames, on both alike
//   place <game frame> <1|2> <x> <z> [yaw]  that player's Gene put there (and turned), on both alike
//   nohitblur <game frame> <0|1>      DBG_NO_HIT_BLUR on/off (the big-hit effect), on both alike
//   onp2 <game frame> <0|1>           every enemy goes for player 2 (1) or chooses as usual (0), on both alike
//   closeup <game frame> <1|2> [frames]  the game's close-up camera (func_00124EC0) on that player's Gene, back to the
//                                     player camera after the frames (default 180), on both alike
//
// Buttons: cross circle square triangle l1 r1 l2 r2 l3 r3 start select up down left right, joined with ','.
// Pad 1 is this machine's player (in netplay: the local one); pad 2 is controller 2 (local co-op only).

#include "ps2x/iop/iop_pad.h"

#include <cstdint>

class PS2Runtime;

namespace kamite::test_control
{
    // test_mode::install: opens the port when KAMITE_TEST_PORT is set.
    void install();
    // test_mode::onFrame, once a game frame (game thread).
    void onFrame(uint8_t *rdram, PS2Runtime *runtime);
    // test_mode's pad tap (IOP thread), before netplay takes the local pad: the held pad replaces the controller's.
    void padTap(uint32_t port, ps2x::iop::PadInputState &state);
}
