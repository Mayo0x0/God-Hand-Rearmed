#pragma once

// Netplay through a relay (tools/netplay_relay/relay.cpp): a reliable byte stream over UDP between the host and
// player 2, which kamite/netplay.cpp uses in place of its TCP socket. Both sides try a direct connection first (UDP
// hole punching: the relay tells each the other's public and LAN address); packets go through the relay until that
// works, and again when the direct path stays silent for 3 s. Lost packets are sent again, so netplay.cpp's messages
// arrive whole and in order either way.
#include <cstddef>
#include <cstdint>
#include <string>

namespace kamite::netplay::udp
{
    // relay: "name[:port]" (UDP port 7779 by default). The host registers `room` and waits for player 2 (blocking);
    // player 2 waits up to timeoutSeconds for the host. False (and a log line) when it fails.
    bool open(bool host, const std::string &relay, uint32_t room, int timeoutSeconds);
    // The host's open failed because the relay gives the room code to another host ("Room code in use.").
    bool roomTaken();
    // The game is closing: tells the other machine at once (it would wait 20 s of silence otherwise).
    void bye();
    // Blocking; false once the link is gone (nothing heard for 20 s).
    bool write(const void *data, size_t size);
    bool read(void *data, size_t size);
}
