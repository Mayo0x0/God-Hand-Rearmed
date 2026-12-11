#pragma once

// Online co-op in lockstep (KAMITE_NET): both machines run the game; only the pads go over the network. The host is
// player 1, the one who joins player 2 (co-op, coop.cpp). The host sends a save state (and its memory card) when the
// other machine is up, both load it, and from then on every game frame starts only once both pads for it are known
// (sent a few frames ahead: KAMITE_NET_DELAY, default 3). The game's camera is P1's on both machines; player
// 2's machine draws with a camera of its own on P2 (coop.cpp drawBegin).
//   KAMITE_NET=host[:port]            wait for player 2 (port default 7700)
//   KAMITE_NET=join:<address>[:port]  be player 2 (at boot: waits for the host, takes its gameplay settings)

#include "ps2_runtime.h"
#include "ps2x/iop/iop_pad.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace kamite::netplay
{
    // main.cpp, after GHR.ini was read and before anything reads the settings: opens the host's port or connects to the
    // host (blocking) and takes its gameplay settings. Sets co-op on and the settings netplay needs on both machines.
    void boot(const std::filesystem::path &exeDir);
    // 0 = no netplay, 1 = the host (player 1), 2 = joined (player 2). Any thread.
    [[nodiscard]] int localPlayer();
    // frame_patches.cpp frameStart, before co-op: the session's start (state, load) and the lockstep. Game thread.
    void onFrame(uint8_t *rdram);
    // The IOP's pad poll (test_mode.cpp padTap): port 0 is this machine's player; port 1 is a pad on both machines.
    void padTap(uint32_t port, ps2x::iop::PadInputState &state);
    // scePadRead's copy (test_mode.cpp padReadCopy): the frame's agreed status bytes 2..19 for port 0 (player 1) and
    // port 1 (player 2). False: not in a session, the game's own read stays.
    bool padRead(uint32_t port, uint32_t slot, uint8_t *status);
    // The test control port's status line (test_control.cpp): role, phase, lockstep frame, desync. Any thread (a racy read).
    [[nodiscard]] std::string statusText();
    // The process ends (main's endProcess): through the relay, tells the other machine at once.
    void shutdown();
}
