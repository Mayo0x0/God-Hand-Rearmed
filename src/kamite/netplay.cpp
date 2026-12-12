// Online co-op in lockstep (netplay.h). Both machines run the same game from the same save state and hand the game the
// same pads on the same frames, so they stay the same without sending anything else; every 30 frames each sends a
// digest of the game's state to the other, which logs the first frame they differ ("DESYNC").
//
// Why this can work here: the game reads its pads through scePadRead (0x397D20) and its disc synchronously, the random
// numbers come from one twister in RAM (0x754250, index 0x3C3D08) that is in the state, and the camera feeds no game
// decision (games/god-hand/NOTES.md "Online": the same run with the camera on player 2 kept every position, hp and
// motion). What would not: settings read at boot that change the game (the host's are taken), the Modern controls
// (their camera turns Gene from the host side: off), EnemiesFollowView (the enemies' cones follow this machine's
// picture: off), the mouse in menus, F-key states and the F2 menu's gameplay switches (not blocked: do not use them).
//
// Wire: TCP, messages [u32 type][u32 size][payload], little-endian.

#include "kamite/netplay.h"
#include "kamite/coop.h"
#include "kamite/net_udp.h"
#include "kamite/log.h"
#include "kamite/test_mode.h"
#include "runtime/ps2_game_menu.h"
#include "runtime/ps2_hotkeys.h"
#include "runtime/ps2_save_state.h"
#include "ps2_host_input.h"
#include "miniz.h"

// After the runtime's headers: windows.h defines EXCEPTION_BREAKPOINT and the like, which ps2_runtime.h has as names.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "Ws2_32.lib")
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace kamite::netplay
{
    namespace
    {
        namespace fs = std::filesystem;
#if defined(_WIN32)
        using Sock = SOCKET;
        constexpr Sock kNoSock = INVALID_SOCKET;
        void closeSock(Sock s) { closesocket(s); }
#else
        using Sock = int;
        constexpr Sock kNoSock = -1;
        void closeSock(Sock s) { close(s); }
#endif
        enum : uint32_t
        {
            kSettings = 1, // host -> join, at connect: "NAME=value" or "NAME" (unset) lines
            kReady = 2,    // join -> host: the game loop runs, send the state (again: a resync, the NetResync key)
            kState = 3,    // host -> join: u32 size, the state file, u32 size, memory card 1 (0: none), u32 first frame,
                           // u32 input delay
            kInput = 4,    // u32 frame, 18 status bytes: this machine's pad for that frame
            kHash = 5,     // u32 frame, u64 digest
            kStateZ = 6,   // host -> join: u32 size, kState's payload deflated (miniz level 1: 54 MB to about 7)
            kPing = 7,     // host -> join at connect: u64 the host's clock; the join sends it back as kPong
            kPong = 8
        };
        constexpr uint32_t kBytes = 18u; // scePadRead's status bytes 2..19: buttons, sticks, pressures
        using Pad = std::array<uint8_t, kBytes>;
        constexpr uint16_t kDefaultPort = 7700u;
        constexpr uint32_t kHashEvery = 30u;

        // GHR.ini settings (as their variables) that change what the game does: the host's go to player 2.
        constexpr const char *kSynced[] = {
            "KAMITE_FPS60",           "KAMITE_L3_DASH",          "KAMITE_ROULETTE_TIMER",     "KAMITE_UNLOCK_HARD",
            "KAMITE_ROULETTE_NO_ORBS", "KAMITE_ROULETTE_CYCLE",  "KAMITE_ROULETTE_INVERT",    "KAMITE_LIFT_CHAIRS",
            "KAMITE_TENSION_PLACABLE", "KAMITE_OFF_THE_CUFF",    "KAMITE_BALL_BUSTER_WOMEN",  "KAMITE_CHARACTER",
            "KAMITE_COSTUME",         "KAMITE_MOD_ORDER",        "KAMITE_MODS_DISABLED",      "KAMITE_STYLE_SWITCHING",
            "KAMITE_BUCK_BREAKER",    "KAMITE_NPC_POSES",        "KAMITE_SPRINT_TRAVERSAL",   "KAMITE_MENU_BUTTONS",
            "KAMITE_MASH_ASSIST",     "KAMITE_MONEY",            "KAMITE_CASH"};
        // On both machines: co-op, the controls whose host side is not in the state off, the enemies' view off.
        constexpr const char *kForced[][2] = {{"KAMITE_COOP", "1"},
                                              {"KAMITE_CONTROL_STYLE", "classic"},
                                              {"KAMITE_KBM_CONTROL_STYLE", "classic"},
                                              {"KAMITE_PAD_STRAFING_TIGER", "0"},
                                              {"KAMITE_STRAFING_TIGER", "0"},
                                              {"KAMITE_ENEMY_VIEW", "0"}};

        int g_role = 0; // 1 host, 2 join
        fs::path g_dir; // <exe>/netplay: the state files
        Sock g_sock = kNoSock;
        bool g_udp = false; // KAMITE_NET_RELAY: the stream is net_udp's (through the relay or punched), not g_sock
        std::mutex g_sendMutex;

        std::mutex g_mutex; // everything the receive thread fills
        std::condition_variable g_cv;
        bool g_closed = false, g_ready = false;
        bool g_lost = false; // the game has seen the session end (lose): the host may take a new player 2 (g_mutex)
        bool g_linked = false; // host: a player 2 is or was connected (not a refused room code) (g_mutex)
        std::string g_state; // join: the host's kState payload
        std::map<uint32_t, Pad> g_remote;
        std::map<uint32_t, uint64_t> g_remoteHash;

        std::mutex g_padMutex;
        Pad g_local{}; // this machine's pad, last poll (IOP thread)

        enum class Phase
        {
            Off,
            Waiting, // host: for player 2's ready; join: for the state
            Saving,
            Loading,
            Running,
            Over
        };
        Phase g_phase = Phase::Off;
        uint32_t g_frame = 0, g_count = 0, g_delay = 3;
        bool g_fixedDelay = false; // KAMITE_NET_DELAY set: else the host picks the delay from the round trips at connect
        std::vector<double> g_rtts; // host: round trips of this player 2's kPings, seconds (g_mutex)
        uint32_t g_saves = 0, g_loads = 0, g_boot = 0, g_base = 0; // g_base: the first frame after the (re)load
        bool g_sentReady = false, g_desync = false;
        uint32_t g_desyncs = 0;      // this session's desyncs (status)
        uint32_t g_lastAutoResync = 0; // g_frame of the last automatic resync request (the join's)
        std::map<uint32_t, Pad> g_mine;
        std::map<uint32_t, uint64_t> g_localHash;
        Pad g_now[2]{};      // the frame's pads: [0] player 1, [1] player 2
        bool g_inject = false;

        Pad neutral()
        {
            Pad p{};
            p[0] = p[1] = 0xFFu;                 // buttons, active low
            p[2] = p[3] = p[4] = p[5] = 0x80u;   // sticks centred
            return p;
        }

        void setEnv(const std::string &name, const char *value)
        {
#if defined(_WIN32)
            _putenv_s(name.c_str(), value ? value : "");
#else
            if (value)
                setenv(name.c_str(), value, 1);
            else
                unsetenv(name.c_str());
#endif
        }

        bool sendAll(const void *data, size_t size)
        {
            if (g_udp)
                return udp::write(data, size);
            const char *p = static_cast<const char *>(data);
            while (size)
            {
                const int n = ::send(g_sock, p, static_cast<int>(std::min<size_t>(size, 1u << 20)), 0);
                if (n <= 0)
                    return false;
                p += n;
                size -= static_cast<size_t>(n);
            }
            return true;
        }
        bool recvAll(void *data, size_t size)
        {
            if (g_udp)
                return udp::read(data, size);
            char *p = static_cast<char *>(data);
            while (size)
            {
                const int n = ::recv(g_sock, p, static_cast<int>(std::min<size_t>(size, 1u << 20)), 0);
                if (n <= 0)
                    return false;
                p += n;
                size -= static_cast<size_t>(n);
            }
            return true;
        }
        void sendMsg(uint32_t type, const void *payload, uint32_t size)
        {
            std::lock_guard<std::mutex> lock(g_sendMutex);
            const uint32_t head[2] = {type, size};
            if ((!g_udp && g_sock == kNoSock) || !sendAll(head, 8u) || (size && !sendAll(payload, size)))
            {
                std::lock_guard<std::mutex> state(g_mutex);
                g_closed = true;
                g_cv.notify_all();
            }
        }
        bool recvMsg(uint32_t &type, std::string &payload)
        {
            uint32_t head[2];
            if (!recvAll(head, 8u) || head[1] > (256u << 20))
                return false;
            type = head[0];
            payload.resize(head[1]);
            return head[1] == 0u || recvAll(payload.data(), head[1]);
        }

        void receiveLoop()
        {
            uint32_t type = 0;
            std::string payload;
            while (recvMsg(type, payload))
            {
                if (type == kPing)
                {
                    sendMsg(kPong, payload.data(), static_cast<uint32_t>(payload.size())); // not under g_mutex: sendMsg may take it
                    continue;
                }
                std::lock_guard<std::mutex> lock(g_mutex);
                if (type == kPong && payload.size() == 8u)
                {
                    int64_t sent;
                    std::memcpy(&sent, payload.data(), 8);
                    g_rtts.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - static_cast<double>(sent) * 1e-9);
                }
                if (type == kReady)
                    g_ready = true;
                else if (type == kState)
                    g_state = std::move(payload);
                else if (type == kStateZ && payload.size() >= 4u)
                {
                    uint32_t size;
                    std::memcpy(&size, payload.data(), 4);
                    std::string state(size, '\0');
                    mz_ulong got = size;
                    if (size <= (256u << 20) &&
                        mz_uncompress(reinterpret_cast<unsigned char *>(state.data()), &got,
                                      reinterpret_cast<const unsigned char *>(payload.data() + 4), static_cast<mz_ulong>(payload.size() - 4u)) == MZ_OK &&
                        got == size)
                        g_state = std::move(state);
                    else
                        KM_ERROR(Game, "netplay: the host's state did not unpack");
                }
                else if (type == kInput && payload.size() == 4u + kBytes)
                {
                    uint32_t frame;
                    std::memcpy(&frame, payload.data(), 4);
                    std::memcpy(g_remote[frame].data(), payload.data() + 4, kBytes);
                }
                else if (type == kHash && payload.size() == 12u)
                {
                    uint32_t frame;
                    uint64_t hash;
                    std::memcpy(&frame, payload.data(), 4);
                    std::memcpy(&hash, payload.data() + 4, 8);
                    g_remoteHash[frame] = hash;
                }
                g_cv.notify_all();
            }
            std::lock_guard<std::mutex> lock(g_mutex);
            g_closed = true;
            g_cv.notify_all();
        }

        void noDelay(Sock s)
        {
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
        }

        void takeSettings(const std::string &text)
        {
            std::istringstream lines(text);
            for (std::string line; std::getline(lines, line);)
            {
                const size_t eq = line.find('=');
                setEnv(line.substr(0, eq), eq == std::string::npos ? nullptr : line.c_str() + eq + 1);
            }
            KM_INFO(Game, "netplay: joined; the host's gameplay settings are in use");
        }

        std::string settingsText()
        {
            std::string out;
            for (const char *name : kSynced)
            {
                const char *v = std::getenv(name);
                out += v ? std::string(name) + "=" + v + "\n" : std::string(name) + "\n";
            }
            return out;
        }

        // ---- the game's state digest -----------------------------------------------------------------------------
        uint8_t *g_ram = nullptr;
        uint32_t rd32(uint32_t a)
        {
            uint32_t v;
            std::memcpy(&v, g_ram + (a & 0x1FFFFFFu), 4);
            return v & 0x1FFFFFFFu;
        }
        bool inRam(uint32_t a, uint32_t size) { return a >= 0x100000u && a < 0x2000000u && size <= 0x2000000u - a; }
        struct Digest
        {
            uint64_t h = 1469598103934665603ull;
            void add(const void *data, size_t size)
            {
                const uint8_t *p = static_cast<const uint8_t *>(data);
                for (size_t i = 0; i < size; ++i)
                    h = (h ^ p[i]) * 1099511628211ull;
            }
            void ram(uint32_t a, uint32_t size)
            {
                if (inRam(a, size))
                    add(g_ram + a, size);
            }
        };
        // A character: position, mode / phase / step / arg (+0x2F4), hp (+0x54A).
        void addObject(Digest &d, uint32_t obj)
        {
            if (!inRam(obj, 0x600u))
                return;
            d.ram(rd32(obj + 0xF0u), 12u);
            d.ram(obj + 0x2F4u, 4u);
            d.ram(obj + 0x54Au, 2u);
        }
        // parts: each part's own digest (twister, P1, P2, save record, then each enemy), for netplay.log.
        uint64_t digest(std::string *summary, std::string *parts = nullptr)
        {
            Digest d;
            std::ostringstream ps;
            ps << std::hex;
            const auto part = [&](const char *name, auto &&add) {
                Digest one;
                add(one);
                add(d);
                if (parts)
                    ps << " " << name << "=" << (one.h & 0xFFFFFFFFu);
            };
            part("rng", [](Digest &x) {
                x.ram(0x3C3D08u, 4u);        // the twister's index
                x.ram(0x754250u, 624u * 4u); // and its state
                x.ram(0x747B10u, 4u);        // Rnd's (0x31CEF8: camera shakes, motion start phases)
            });
            // co-op's P1: GameWork's player (0x747A94) is P2 while P2 leads (his roulette), and P1 went unchecked
            const uint32_t p1 = coop::player1Object() ? coop::player1Object() : rd32(0x747A94u), p2 = coop::player2Object();
            part("p1", [&](Digest &x) { addObject(x, p1); });
            part("p2", [&](Digest &x) { addObject(x, p2); });
            part("save", [](Digest &x) { x.ram(rd32(0x569B70u), 0x288u); }); // gold, level, items, vital
            uint32_t slot = rd32(0x5864F0u + 0x500u), enemies = 0;
            for (int guard = 0; guard < 64 && inRam(slot, 16u); ++guard)
            {
                const uint32_t em = rd32(slot + 8u);
                slot = rd32(slot + 4u);
                if (!inRam(em, 0x600u))
                    continue;
                uint16_t kind;
                std::memcpy(&kind, g_ram + em + 0x2FEu, 2);
                if (kind < 0x200u || kind >= 0x280u)
                    continue;
                part(("em@" + std::to_string(em)).c_str(), [&](Digest &x) { addObject(x, em); });
                ++enemies;
            }
            if (parts)
                *parts = ps.str();
            if (summary)
            {
                const auto pos = [](uint32_t obj) {
                    std::ostringstream s;
                    const uint32_t v = inRam(obj, 0x600u) ? rd32(obj + 0xF0u) : 0u;
                    if (!inRam(v, 12u))
                        return std::string("-");
                    float x, z;
                    std::memcpy(&x, g_ram + v, 4);
                    std::memcpy(&z, g_ram + v + 8u, 4);
                    s.setf(std::ios::fixed);
                    s.precision(2);
                    s << "(" << x << ", " << z << ")";
                    return s.str();
                };
                std::ostringstream s;
                s << "p1 " << pos(p1) << " p2 " << pos(p2) << " enemies " << enemies;
                *summary = s.str();
            }
            return d.h;
        }

        // For finding a desync: the RAM at the last few digest frames; at the first desync each machine writes the one of
        // that frame to netplay/desync_p<player>_<frame>.ram, and the digest lines go to netplay/netplay.log too.
        std::map<uint32_t, std::vector<uint8_t>> g_snaps;
        uint32_t g_desyncFrame = ~0u;
        void note(const std::string &line)
        {
            std::ofstream(g_dir / "netplay.log", std::ios::app) << line << std::endl;
        }

        void compareHashes()
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto it = g_localHash.begin(); it != g_localHash.end();)
            {
                const auto other = g_remoteHash.find(it->first);
                if (other == g_remoteHash.end())
                {
                    ++it;
                    continue;
                }
                if (other->second != it->second && !g_desync)
                {
                    g_desync = true;
                    g_desyncFrame = it->first;
                    KM_ERROR(Game, "netplay: DESYNC at frame " << it->first << ": this machine 0x" << std::hex << it->second
                                                               << ", the other 0x" << other->second);
                }
                g_remoteHash.erase(other);
                it = g_localHash.erase(it);
            }
        }

        bool readFile(const fs::path &path, std::string &out)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return false;
            std::ostringstream s;
            s << in.rdbuf();
            out = s.str();
            return true;
        }
        fs::path cardPath() { return PS2Runtime::getIoPaths().mcRoot.parent_path() / "Mcd001.ps2"; }

        // The input delay from the round trips at connect: a pad sent at frame f must be at the other machine by frame
        // f + delay, so one way (half the second-slowest round trip: some jitter, not one outlier) plus 8 ms in frames,
        // and one more. 2 on a LAN, about 4 at 60 ms. Without samples (none answered yet) it stays as it was.
        uint32_t pickDelay()
        {
            std::vector<double> rtts;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                rtts = g_rtts;
            }
            if (rtts.empty())
                return g_delay;
            std::sort(rtts.begin(), rtts.end());
            const double rtt = rtts[rtts.size() >= 2u ? rtts.size() - 2u : 0u];
            const uint32_t delay = std::clamp(static_cast<uint32_t>(std::ceil((rtt / 2.0 + 0.008) * 60.0)) + 1u, 2u, 10u);
            KM_INFO(Game, "netplay: round trip " << static_cast<int>(rtt * 1000.0 + 0.5) << " ms (" << rtts.size() << " samples), input delay " << delay << " frames");
            return delay;
        }

        void startRunning()
        {
            // A resync goes on from a frame past every one still on the wire (g_base): the other's pads and digests for
            // the new frames may already be here, the older ones go.
            g_frame = g_base;
            g_mine.clear();
            g_localHash.clear();
            g_snaps.clear();
            g_desync = false;
            g_desyncFrame = ~0u;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_remote.erase(g_remote.begin(), g_remote.lower_bound(g_base));
                g_ready = false; // a resync asked while this one ran is this one
                g_remoteHash.erase(g_remoteHash.begin(), g_remoteHash.lower_bound(g_base));
            }
            for (uint32_t f = g_base; f < g_base + g_delay; ++f)
            {
                g_mine[f] = neutral();
                std::lock_guard<std::mutex> lock(g_mutex);
                g_remote.emplace(f, neutral());
            }
            g_phase = Phase::Running;
            note("--- running, player " + std::to_string(g_role) + ", from frame " + std::to_string(g_base));
            KM_INFO(Game, "netplay: running, you are player " << g_role << ", input delay " << g_delay << " frames");
        }

        void lose(const char *why)
        {
            g_phase = Phase::Over;
            g_inject = false;
            KM_WARN(Game, "netplay: " << why << " at frame " << g_frame << "; this machine plays on alone"
                                      << (g_role == 1 ? " until player 2 joins again" : ""));
            if (g_role == 1)
                ps2x::menu::notify("Player 2 left. Waiting for player 2 to join again", 6.0f);
            std::lock_guard<std::mutex> lock(g_mutex);
            g_lost = true;
            g_cv.notify_all();
        }

        // The host's connection thread. After a session ends (player 2's game closed, the link died) it takes the next
        // player 2: the TCP listener stays open, the relay link is opened again on the same socket (same room code).
        // The game goes on alone meanwhile; once the new player 2's game is up (his kReady) onFrame's Over sends the
        // state as at the start.
        void hostLoop(const std::string relay, uint32_t room, Sock listener)
        {
            for (bool first = true;; first = false)
            {
                if (!first)
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_cv.wait(lock, [] { return g_lost; }); // not while the game still waits on the old session
                }
                if (g_udp)
                {
                    if (!udp::open(true, relay, room, 0))
                    {
                        if (udp::roomTaken())
                        {
                            KM_ERROR(Game, "netplay: room code " << room << " is taken on the relay by another host; pick another");
                            ps2x::menu::notify("Netplay: room code " + std::to_string(room) +
                                                   " is taken by another host. Restart with another code", 30.0f);
                        }
                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_closed = true;
                        g_cv.notify_all();
                        return;
                    }
                }
                else
                {
                    const Sock s = ::accept(listener, nullptr, nullptr);
                    if (s == kNoSock)
                        return;
                    noDelay(s);
                    std::lock_guard<std::mutex> send(g_sendMutex);
                    if (g_sock != kNoSock)
                        closeSock(g_sock);
                    g_sock = s;
                }
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_closed = g_ready = g_lost = false;
                    g_linked = true;
                    g_state.clear();
                    g_remote.clear();
                    g_remoteHash.clear();
                    g_rtts.clear();
                }
                const std::string text = settingsText();
                sendMsg(kSettings, text.data(), static_cast<uint32_t>(text.size()));
                std::thread([] { // round trips for the input delay, while player 2's game boots
                    for (int i = 0; i < 20; ++i)
                    {
                        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        sendMsg(kPing, &now, 8u);
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                }).detach();
                KM_INFO(Game, "netplay: player 2 connected" << (first ? "" : " again"));
                receiveLoop();
            }
        }

        std::chrono::steady_clock::time_point g_stepDone; // when the last frame's input was all here
        void step()
        {
            // This machine's own frame, from the last frame's input to this one's (a hitch here makes the other wait).
            const auto start = std::chrono::steady_clock::now();
            if (g_stepDone.time_since_epoch().count())
                if (const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(start - g_stepDone).count(); ms >= 80)
                    KM_INFO(Game, "netplay: frame " << g_frame << " took " << ms << " ms on this machine");
            Pad local;
            {
                std::lock_guard<std::mutex> lock(g_padMutex);
                local = g_local;
            }
            const uint32_t ahead = g_frame + g_delay;
            g_mine[ahead] = local;
            uint8_t msg[4 + kBytes];
            std::memcpy(msg, &ahead, 4);
            std::memcpy(msg + 4, local.data(), kBytes);
            sendMsg(kInput, msg, sizeof(msg));

            Pad theirs;
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                auto waited = std::chrono::steady_clock::now();
                while (!g_remote.count(g_frame) && !g_closed && g_state.empty())
                    if (g_cv.wait_for(lock, std::chrono::seconds(5)) == std::cv_status::timeout)
                        KM_INFO(Game, "netplay: frame " << g_frame << ": waiting for player " << (g_role == 1 ? 2 : 1) << " ("
                                                        << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - waited).count()
                                                        << " s)");
                if (!g_remote.count(g_frame) && !g_state.empty())
                {
                    g_phase = Phase::Waiting; // the host's state for a resync: loaded at the next frame
                    return;
                }
                if (!g_remote.count(g_frame))
                {
                    lock.unlock();
                    lose("the connection is gone");
                    return;
                }
                theirs = g_remote[g_frame];
                // A frame held up by the other machine (its room load, a hitch): logged from 50 ms, to tell the FPS dips
                // after room changes apart from this machine's own.
                if (const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - waited).count(); ms >= 50)
                    KM_INFO(Game, "netplay: frame " << g_frame << " waited " << ms << " ms for player " << (g_role == 1 ? 2 : 1));
                g_stepDone = std::chrono::steady_clock::now();
                g_remote.erase(g_remote.begin(), g_remote.find(g_frame));
            }
            const Pad mine = g_mine[g_frame];
            g_mine.erase(g_mine.begin(), g_mine.find(g_frame));
            g_now[0] = g_role == 1 ? mine : theirs;
            g_now[1] = g_role == 1 ? theirs : mine;
            g_inject = true;

            // KAMITE_NET_TEST_DESYNC=<frame>: this machine's twister is changed at that frame (tests the desync dump).
            static const long testDesync = [] { const char *v = std::getenv("KAMITE_NET_TEST_DESYNC"); return v ? std::atol(v) : -1L; }();
            if (testDesync >= 0 && g_frame == static_cast<uint32_t>(testDesync))
                g_ram[0x754250u] ^= 1u;
            if (g_frame % kHashEvery == 0u)
            {
                std::string summary;
                std::string parts;
                const uint64_t h = digest(g_frame % 300u == 0u ? &summary : nullptr, &parts);
                uint8_t hm[12];
                std::memcpy(hm, &g_frame, 4);
                std::memcpy(hm + 4, &h, 8);
                sendMsg(kHash, hm, sizeof(hm));
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_localHash[g_frame] = h;
                }
                if (!g_desync)
                {
                    g_snaps[g_frame].assign(g_ram, g_ram + 0x2000000u);
                    while (g_snaps.size() > 4u)
                        g_snaps.erase(g_snaps.begin());
                }
                compareHashes();
                if (g_desyncFrame != ~0u)
                {
                    std::ostringstream line;
                    line << "DESYNC at frame " << g_desyncFrame << " (found at frame " << g_frame << ")";
                    const auto snap = g_snaps.find(g_desyncFrame);
                    if (snap != g_snaps.end())
                    {
                        const fs::path file = g_dir / ("desync_p" + std::to_string(g_role) + "_" + std::to_string(g_desyncFrame) + ".ram");
                        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char *>(snap->second.data()), snap->second.size());
                        line << ", RAM in " << file.filename().string();
                    }
                    note(line.str());
                    KM_ERROR(Game, "netplay: " << line.str());
                    g_snaps.clear();
                    g_desyncFrame = ~0u;
                    ++g_desyncs;
                    // The join asks for the host's state at once, as the NetResync key does (KAMITE_NET_AUTO_RESYNC=0: not;
                    // at most once a minute, so a desync that comes back at once does not loop on state transfers).
                    static const bool autoResync = [] { const char *v = std::getenv("KAMITE_NET_AUTO_RESYNC"); return !v || *v != '0'; }();
                    if (autoResync && g_role == 2 && (g_lastAutoResync == 0u || g_frame - g_lastAutoResync >= 3600u))
                    {
                        g_lastAutoResync = g_frame;
                        note("--- automatic resync asked at frame " + std::to_string(g_frame));
                        KM_INFO(Game, "netplay: out of sync, asking the host for its state");
                        sendMsg(kReady, nullptr, 0u);
                    }
                    ps2x::menu::notify(autoResync ? "Netplay: out of sync, syncing again" : "Netplay: out of sync", 4.0f);
                }
                {
                    std::ostringstream line;
                    line << "frame " << g_frame << " digest 0x" << std::hex << h << std::dec;
                    if (!summary.empty())
                        line << " " << summary;
                    line << " |" << parts;
                    note(line.str());
                }
                if (!summary.empty())
                    KM_INFO(Game, "netplay: frame " << g_frame << " digest 0x" << std::hex << h << std::dec << " " << summary
                                                    << (g_desync ? " (desynced)" : ""));
            }
            ++g_frame;
        }
    }

    void boot(const fs::path &exeDir)
    {
        const char *v = std::getenv("KAMITE_NET");
        if (!v || !*v)
            return;
        const std::string spec(v);
        std::string address;
        uint16_t port = kDefaultPort;
        if (spec.rfind("host", 0) == 0)
        {
            g_role = 1;
            if (spec.size() > 5u)
                port = static_cast<uint16_t>(std::strtoul(spec.c_str() + 5, nullptr, 10));
        }
        else if (spec.rfind("join", 0) == 0)
        {
            g_role = 2;
            address = spec.size() > 5u ? spec.substr(5) : std::string();
            if (const size_t colon = address.rfind(':'); colon != std::string::npos && address.find(':') == colon)
            {
                port = static_cast<uint16_t>(std::strtoul(address.c_str() + colon + 1, nullptr, 10));
                address.resize(colon);
            }
        }
        else
        {
            KM_ERROR(Game, "netplay: KAMITE_NET=" << spec << ": use host[:port] or join:<address>[:port] (join alone with KAMITE_NET_RELAY)");
            return;
        }
#if defined(_MSC_VER) && defined(_M_X64)
        // The UCRT's sin / cos / atan2 / exp take FMA3 code on CPUs that have it, which can round differently: online
        // both machines take the plain SSE2 code, so the host-side maths (60 FPS poses and the like) match bit for bit.
        _set_FMA3_enable(0);
#endif
        // A quick save / load or the mouse on one machine only is a desync: online neither does anything.
        ps2x::savestate::setQuickBlocked(true);
        ps2_host_input::setMouseOff(true);
        if (const char *d = std::getenv("KAMITE_NET_DELAY"); d && *d)
            g_delay = std::max(1u, std::min(30u, static_cast<uint32_t>(std::strtoul(d, nullptr, 10)))), g_fixedDelay = true;
        g_local = neutral();
        g_dir = exeDir / "netplay";
        std::error_code ec;
        fs::create_directories(g_dir, ec);
#if defined(_WIN32)
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        // KAMITE_NET_RELAY=name[:port] (tools/netplay_relay): through the relay, punched when the routers allow it, with
        // KAMITE_NET_ROOM the room code (the host's own pick; 0 or none: the relay picks one and the log names it).
        const std::string relay = std::getenv("KAMITE_NET_RELAY") ? std::getenv("KAMITE_NET_RELAY") : "";
        const uint32_t room = std::getenv("KAMITE_NET_ROOM") ? static_cast<uint32_t>(std::strtoul(std::getenv("KAMITE_NET_ROOM"), nullptr, 10)) : 0u;
        g_udp = !relay.empty();
        if (g_udp && g_role == 2 && room == 0)
        {
            KM_ERROR(Game, "netplay: joining through the relay needs KAMITE_NET_ROOM, the host's room code");
            g_role = 0;
            return;
        }
        if (g_udp && g_role == 1)
            std::thread(hostLoop, relay, room, kNoSock).detach();
        else if (g_role == 1)
        {
            const Sock listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            int one = 1;
            setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
            sockaddr_in at{};
            at.sin_family = AF_INET;
            at.sin_port = htons(port);
            at.sin_addr.s_addr = htonl(INADDR_ANY);
            if (listener == kNoSock || ::bind(listener, reinterpret_cast<sockaddr *>(&at), sizeof(at)) != 0 || ::listen(listener, 1) != 0)
            {
                KM_ERROR(Game, "netplay: cannot open port " << port);
                g_role = 0;
                return;
            }
            KM_INFO(Game, "netplay: host, waiting for player 2 on port " << port);
            std::thread(hostLoop, std::string(), 0u, listener).detach();
        }
        else if (g_udp)
        {
            uint32_t type = 0;
            std::string text;
            if (!udp::open(false, relay, room, 120) || !recvMsg(type, text) || type != kSettings) // 2 minutes for the host
            {
                KM_ERROR(Game, "netplay: no host in room " << room << " on the relay " << relay);
                g_role = 0;
                return;
            }
            takeSettings(text);
            std::thread(receiveLoop).detach();
        }
        else
        {
            addrinfo hints{}, *found = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            if (getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found)
            {
                KM_ERROR(Game, "netplay: cannot resolve " << address);
                g_role = 0;
                return;
            }
            KM_INFO(Game, "netplay: joining " << address << ":" << port);
            for (int attempt = 0; attempt < 120 && g_sock == kNoSock; ++attempt) // up to 2 minutes for the host
            {
                const Sock s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (::connect(s, found->ai_addr, static_cast<int>(found->ai_addrlen)) == 0)
                    g_sock = s;
                else
                {
                    closeSock(s);
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }
            freeaddrinfo(found);
            uint32_t type = 0;
            std::string text;
            if (g_sock == kNoSock || !recvMsg(type, text) || type != kSettings)
            {
                KM_ERROR(Game, "netplay: no host at " << address << ":" << port);
                g_role = 0;
                return;
            }
            noDelay(g_sock);
            takeSettings(text);
            std::thread(receiveLoop).detach();
        }
        for (const auto &f : kForced)
            setEnv(f[0], f[1]);
        g_phase = Phase::Waiting;
    }

    int localPlayer() { return g_role; }

    void shutdown()
    {
        if (g_udp && g_role != 0)
            udp::bye();
    }

    void onFrame(uint8_t *rdram)
    {
        g_ram = rdram;
        const bool resyncKey = ps2x::hotkeys::take(ps2x::hotkeys::Action::NetResync); // taken in every phase: no late press
        switch (g_phase)
        {
        case Phase::Waiting:
            if (g_role == 2)
            {
                if (!g_sentReady && ++g_boot >= 30u) // the game loop is up
                {
                    sendMsg(kReady, nullptr, 0u);
                    g_sentReady = true;
                    KM_INFO(Game, "netplay: ready, waiting for the host's state");
                }
                std::string state;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    state.swap(g_state);
                }
                if (state.size() < 8u)
                    return;
                uint32_t size, card;
                std::memcpy(&size, state.data(), 4);
                if (size + 8u > state.size())
                    return;
                std::memcpy(&card, state.data() + 4u + size, 4);
                g_base = 0;
                if (12u + size + card <= state.size())
                    std::memcpy(&g_base, state.data() + 8u + size + card, 4);
                if (16u + size + card <= state.size())
                    std::memcpy(&g_delay, state.data() + 12u + size + card, 4); // the host's: both must schedule alike
                const fs::path file = g_dir / "join.state";
                std::ofstream(file, std::ios::binary | std::ios::trunc).write(state.data() + 4, size);
                if (card && 8u + size + card <= state.size())
                {
                    // In place (the card may be open): the host's card, so saves and the game's card checks agree.
                    std::error_code ec;
                    fs::create_directories(cardPath().parent_path(), ec);
                    std::fstream out(cardPath(), std::ios::binary | std::ios::in | std::ios::out);
                    if (!out)
                        out.open(cardPath(), std::ios::binary | std::ios::out | std::ios::trunc);
                    out.write(state.data() + 8 + size, card);
                }
                g_loads = ps2x::savestate::loadCount();
                ps2x::savestate::requestLoad(file);
                g_phase = Phase::Loading;
                KM_INFO(Game, "netplay: the host's state arrived (" << (size >> 10) << " KB, card " << (card >> 10) << " KB), loading");
                return;
            }
            {
                bool left;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    left = !g_ready && g_closed && g_linked; // player 2 left before his game was up
                    if (!g_ready && !left)
                        return;
                    g_ready = false;
                }
                if (left)
                {
                    lose("player 2 left before the start");
                    return;
                }
            }
            g_saves = ps2x::savestate::saveCount();
            ps2x::savestate::requestSave(g_dir / "host.state");
            g_phase = Phase::Saving;
            return;
        case Phase::Saving:
        {
            if (ps2x::savestate::saveCount() == g_saves)
                return;
            std::string state, card;
            if (!readFile(g_dir / "host.state", state))
            {
                lose("the state could not be saved");
                return;
            }
            readFile(cardPath(), card);
            std::string msg(4u, '\0');
            uint32_t n = static_cast<uint32_t>(state.size());
            std::memcpy(msg.data(), &n, 4);
            msg += state;
            n = static_cast<uint32_t>(card.size());
            msg.append(reinterpret_cast<const char *>(&n), 4);
            msg += card;
            msg.append(reinterpret_cast<const char *>(&g_base), 4);
            if (!g_fixedDelay)
                g_delay = pickDelay();
            msg.append(reinterpret_cast<const char *>(&g_delay), 4);
            std::string packed(4u + mz_compressBound(static_cast<mz_ulong>(msg.size())), '\0');
            mz_ulong packedSize = static_cast<mz_ulong>(packed.size() - 4u);
            n = static_cast<uint32_t>(msg.size());
            std::memcpy(packed.data(), &n, 4);
            if (mz_compress2(reinterpret_cast<unsigned char *>(packed.data() + 4), &packedSize,
                             reinterpret_cast<const unsigned char *>(msg.data()), static_cast<mz_ulong>(msg.size()), 1) == MZ_OK)
            {
                packed.resize(4u + packedSize);
                sendMsg(kStateZ, packed.data(), static_cast<uint32_t>(packed.size()));
            }
            else
                sendMsg(kState, msg.data(), static_cast<uint32_t>(msg.size()));
            g_loads = ps2x::savestate::loadCount();
            ps2x::savestate::requestLoad(g_dir / "host.state"); // both start from the same loaded state
            g_phase = Phase::Loading;
            KM_INFO(Game, "netplay: state sent to player 2 (" << (state.size() >> 10) << " KB, card " << (card.size() >> 10) << " KB, "
                                                              << (packed.size() >> 10) << " KB packed)");
            return;
        }
        case Phase::Loading:
            if (ps2x::savestate::loadCount() != g_loads)
                startRunning();
            else
                return;
            [[fallthrough]];
        case Phase::Running:
            // KAMITE_NET_TEST_RESYNC=<frame>: this machine asks for a resync at that frame, as the key does (tests).
            static const long testResync = [] { const char *v = std::getenv("KAMITE_NET_TEST_RESYNC"); return v ? std::atol(v) : -1L; }();
            if (resyncKey || (testResync >= 0 && g_frame == static_cast<uint32_t>(testResync)))
            {
                note("--- resync asked here at frame " + std::to_string(g_frame));
                KM_INFO(Game, "netplay: resync asked at frame " << g_frame);
                if (g_role == 2)
                    sendMsg(kReady, nullptr, 0u); // the host saves and sends its state, as at the start
                else
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_ready = true;
                }
            }
            if (g_role == 1)
            {
                bool resync;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    resync = g_ready;
                }
                if (resync)
                {
                    // Past the frames the join may still run on its buffered pads, on the digest grid.
                    g_base = (g_frame / kHashEvery + 10u) * kHashEvery;
                    note("--- resync from frame " + std::to_string(g_frame) + ": the state goes to player 2");
                    KM_INFO(Game, "netplay: resync at frame " << g_frame << ", saving the state");
                    g_phase = Phase::Waiting; // saves and sends, as at the start
                    return;
                }
            }
            step();
            return;
        case Phase::Over:
            if (g_role != 1)
                return;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (!g_ready) // a new player 2's game is up (hostLoop took him)
                    return;
            }
            g_base = (g_frame / kHashEvery + 10u) * kHashEvery;
            note("--- player 2 joined again at frame " + std::to_string(g_frame) + ": the state goes to him");
            KM_INFO(Game, "netplay: player 2 joined again, saving the state");
            ps2x::menu::notify("Player 2 joined again", 4.0f);
            g_phase = Phase::Waiting; // saves and sends, as at the start
            return;
        default:
            return;
        }
    }

    void padTap(uint32_t port, ps2x::iop::PadInputState &state)
    {
        if (g_role == 0)
            return;
        if (port == 1u)
        {
            state = {}; // a pad 2 on both machines; its bytes come from the session (padRead)
            state.connected = true;
            return;
        }
        if (g_role == 2 && std::getenv("KAMITE_COOP_TEST_P2"))
            coop::testPad2(state); // test: player 2's scripted pad (walk and punch) as this machine's
        uint8_t status[32];
        test_mode::padStatus(state, status);
        std::lock_guard<std::mutex> lock(g_padMutex);
        std::memcpy(g_local.data(), status + 2, kBytes);
    }

    std::string statusText()
    {
        static const char *const kPhases[] = {"off", "waiting", "saving", "loading", "running", "over"};
        return "net=" + std::to_string(g_role) + " phase=" + kPhases[static_cast<int>(g_phase)] + " netframe=" +
               std::to_string(g_frame) + " desync=" + (g_desync ? "1" : "0") + " desyncs=" + std::to_string(g_desyncs) +
               " delay=" + std::to_string(g_delay);
    }

    bool padRead(uint32_t port, uint32_t slot, uint8_t *status)
    {
        if (!g_inject || slot != 0u || port > 1u)
            return false;
        std::memcpy(status, g_now[port].data(), kBytes);
        return true;
    }
}
