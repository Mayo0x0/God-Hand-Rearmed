// The test control port (test_control.h): a thread answering one connection at a time on 127.0.0.1.
#include "kamite/test_control.h"
#include "kamite/coop.h"
#include "kamite/game_layout.h"
#include "kamite/log.h"
#include "kamite/netplay.h"
#include "runtime/gs/gs_snapshot.h"
#include "runtime/ps2_game_menu.h"
#include "ps2_runtime.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace kamite::test_control
{
    namespace
    {
#if defined(_WIN32)
        using Sock = SOCKET;
        constexpr Sock kNoSock = INVALID_SOCKET;
        void closeSock(Sock s) { closesocket(s); }
#else
        using Sock = int;
        constexpr Sock kNoSock = -1;
        void closeSock(Sock s) { close(s); }
#endif
        constexpr uint32_t kRamMask = 0x1FFFFFFu;

        struct Held
        {
            bool on = false;
            ps2x::iop::PadInputState state{};
            uint32_t frames = 0; // left; 0 = until the next pad command
        };

        std::mutex g_mutex;
        std::condition_variable g_cv;
        Held g_pad[2];
        uint32_t g_frames = 0;              // game frames since boot (onFrame)
        std::atomic<uint8_t *> g_rdram{nullptr};
        std::vector<std::pair<uint32_t, std::string>> g_dumps; // dump: (game frame count, file), g_mutex
        std::atomic<bool> g_quit{false};
        std::vector<uint32_t> g_weaken; // weaken: game frame counts, g_mutex
        std::vector<std::pair<uint32_t, int>> g_down; // down: (game frame count, way: 0..3 quarter turns from ahead), g_mutex
        uint32_t g_downEnemy = 0, g_downUntil = 0; // the enemy held down, until that game frame count
        struct CloseUp { uint32_t frame; int player; uint32_t frames; };
        std::vector<CloseUp> g_closeUps; // closeup, g_mutex
        std::vector<std::pair<uint32_t, int>> g_onP2; // onp2: (game frame, on), g_mutex
        std::vector<std::pair<uint32_t, int>> g_noHitBlur; // nohitblur: (game frame, on), g_mutex
        struct Place { uint32_t frame; int player; float x, z, yaw; };
        std::vector<Place> g_places; // place, g_mutex
        std::atomic<uint32_t> g_p1Object{0}; // co-op's player 1: GameWork's player is P2 while P2 leads (his roulette)

        uint32_t ram32(const uint8_t *rdram, uint32_t address)
        {
            uint32_t v;
            std::memcpy(&v, rdram + (address & kRamMask & ~3u), 4);
            return v;
        }

        // An object's live position (GameObj +0xF0, a cVec *), "x,y,z" or "-".
        std::string position(const uint8_t *rdram, uint32_t object)
        {
            if (object == 0u)
                return "-";
            const uint32_t pos = ram32(rdram, object + 0xF0u);
            if (pos == 0u)
                return "-";
            float v[3];
            std::memcpy(v, rdram + (pos & kRamMask & ~3u), sizeof(v));
            char text[96];
            std::snprintf(text, sizeof(text), "%.1f,%.1f,%.1f", v[0], v[1], v[2]);
            return text;
        }

        float axisValue(const std::string &text)
        {
            return std::max(-1.0f, std::min(1.0f, std::strtof(text.c_str(), nullptr)));
        }

        uint8_t axisByte(float v) { return static_cast<uint8_t>(std::lround(127.5f + v * 127.5f)); }

        bool setButtons(const std::string &list, ps2x::iop::PadInputState &state)
        {
            using namespace ps2x::iop;
            struct Name
            {
                const char *name;
                uint16_t bit;
                int pressure; // PadPressure index or -1
            };
            static const Name kNames[] = {
                {"select", PadButton::Select, -1},
                {"l3", PadButton::L3, -1},
                {"r3", PadButton::R3, -1},
                {"start", PadButton::Start, -1},
                {"up", PadButton::Up, static_cast<int>(PadPressure::Up)},
                {"right", PadButton::Right, static_cast<int>(PadPressure::Right)},
                {"down", PadButton::Down, static_cast<int>(PadPressure::Down)},
                {"left", PadButton::Left, static_cast<int>(PadPressure::Left)},
                {"l2", PadButton::L2, static_cast<int>(PadPressure::L2)},
                {"r2", PadButton::R2, static_cast<int>(PadPressure::R2)},
                {"l1", PadButton::L1, static_cast<int>(PadPressure::L1)},
                {"r1", PadButton::R1, static_cast<int>(PadPressure::R1)},
                {"triangle", PadButton::Triangle, static_cast<int>(PadPressure::Triangle)},
                {"circle", PadButton::Circle, static_cast<int>(PadPressure::Circle)},
                {"cross", PadButton::Cross, static_cast<int>(PadPressure::Cross)},
                {"square", PadButton::Square, static_cast<int>(PadPressure::Square)},
            };
            if (list == "none")
                return true;
            std::stringstream in(list);
            std::string item;
            while (std::getline(in, item, ','))
            {
                const Name *found = nullptr;
                for (const Name &n : kNames)
                    if (item == n.name)
                        found = &n;
                if (!found)
                    return false;
                state.buttons |= found->bit;
                if (found->pressure >= 0)
                    state.pressure[static_cast<size_t>(found->pressure)] = 0xFFu;
            }
            return true;
        }

        std::string commandPad(std::istringstream &in)
        {
            int player = 0;
            std::string buttons;
            in >> player >> buttons;
            if ((player != 1 && player != 2) || buttons.empty())
                return "error: pad <1|2> <buttons|none> [lx= ly= rx= ry= frames=]";
            Held held;
            held.on = true;
            held.state.connected = true;
            if (!setButtons(buttons, held.state))
                return "error: unknown button in " + buttons;
            std::string option;
            while (in >> option)
            {
                const size_t eq = option.find('=');
                const std::string key = option.substr(0, eq), value = eq == std::string::npos ? "" : option.substr(eq + 1);
                if (key == "lx")
                    held.state.leftX = axisByte(axisValue(value));
                else if (key == "ly")
                    held.state.leftY = axisByte(axisValue(value));
                else if (key == "rx")
                    held.state.rightX = axisByte(axisValue(value));
                else if (key == "ry")
                    held.state.rightY = axisByte(axisValue(value));
                else if (key == "frames")
                    held.frames = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
                else
                    return "error: unknown option " + option;
            }
            std::lock_guard<std::mutex> lock(g_mutex);
            g_pad[player - 1] = held;
            return "ok";
        }

        // Answers after `frames` game frames (or "error" if the game stops counting for 30 s: a load, a hang).
        std::string commandWait(uint32_t frames)
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            const uint32_t until = g_frames + frames;
            uint32_t seen = g_frames;
            while (static_cast<int32_t>(g_frames - until) < 0)
            {
                if (!g_cv.wait_for(lock, std::chrono::seconds(30), [&] { return g_frames != seen; }))
                    return "error: no game frame for 30 s (frame " + std::to_string(g_frames) + ")";
                seen = g_frames;
            }
            return "ok frame=" + std::to_string(g_frames);
        }

        std::string commandShot(const std::string &path)
        {
            if (path.empty())
                return "error: shot <path>";
            const uint64_t before = ps2x::gs::snapshotsTaken();
            if (!ps2x::gs::requestSnapshot(path))
                return "error: no PCSX2 GS (Renderer=pcsx2)";
            for (int i = 0; i < 500; ++i) // 5 s: the GS presents at least every few fields
            {
                if (ps2x::gs::snapshotsTaken() != before)
                    return "ok " + path; // handed to the GS; the file follows shortly (ghrctl.py waits for it)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return "error: the GS took no picture in 5 s";
        }

        std::string commandStatus()
        {
            const uint8_t *rdram = g_rdram.load();
            uint32_t frames;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                frames = g_frames;
            }
            std::ostringstream out;
            out << "ok frames=" << frames;
            if (rdram)
            {
                namespace GW = game::GameWork;
                char room[16];
                uint16_t r;
                std::memcpy(&r, rdram + GW::kAddress + GW::kRoom, 2);
                std::snprintf(room, sizeof(room), "%04X", r);
                out << " gameframe=" << ram32(rdram, GW::kAddress + GW::kFrameCount) << " room=" << room
                    << " p1=" << position(rdram, g_p1Object.load())
                    << " p2=" << position(rdram, coop::player2Object());
                // screen: the open sub screen (-1 none, 0 the pause menu); controls: 0 while the game has them off
                // (STP_KEY: cutscenes, talks)
                const uint32_t sub = ram32(rdram, game::SubScr::kPointer);
                out << " screen=" << (sub ? static_cast<int32_t>(ram32(rdram, sub + game::SubScr::kKind)) : -1)
                    << " controls=" << ((ram32(rdram, GW::kAddress + GW::kFlags5D8) & game::Stp::kKey) ? 0 : 1);
            }
            out << ' ' << netplay::statusText();
            // The on-screen notice (ps2x::menu::notify) while it shows; GHR draws it over the picture, not in the GS image.
            std::string notice;
            float alpha = 0.0f;
            if (ps2x::menu::notice(notice, alpha))
            {
                std::replace(notice.begin(), notice.end(), ' ', '_');
                out << " notice=" << notice;
            }
            return out.str();
        }

        std::string commandPeek(std::istringstream &in)
        {
            std::string addressText;
            uint32_t bytes = 0;
            in >> addressText >> bytes;
            const uint8_t *rdram = g_rdram.load();
            if (!rdram)
                return "error: the game has not started";
            const uint32_t address = static_cast<uint32_t>(std::strtoul(addressText.c_str(), nullptr, 16)) & kRamMask;
            bytes = std::min(bytes, 4096u);
            if (address + bytes > kRamMask + 1u)
                return "error: past the end of RAM";
            std::string out = "ok ";
            char hex[3];
            for (uint32_t i = 0; i < bytes; ++i)
            {
                std::snprintf(hex, sizeof(hex), "%02x", rdram[address + i]);
                out += hex;
            }
            return out;
        }

        std::string answer(const std::string &line)
        {
            std::istringstream in(line);
            std::string command;
            in >> command;
            if (command == "pad")
                return commandPad(in);
            if (command == "release")
            {
                int player = 0;
                in >> player;
                std::lock_guard<std::mutex> lock(g_mutex);
                for (int p = 0; p < 2; ++p)
                    if (player == 0 || player == p + 1)
                        g_pad[p] = {};
                return "ok";
            }
            if (command == "wait")
            {
                uint32_t frames = 0;
                in >> frames;
                return commandWait(frames);
            }
            if (command == "shot")
            {
                std::string path;
                std::getline(in >> std::ws, path);
                return commandShot(path);
            }
            if (command == "status")
                return commandStatus();
            if (command == "peek")
                return commandPeek(in);
            if (command == "weaken")
            {
                uint32_t frame = 0;
                if (!(in >> frame))
                    return "error: weaken <game frame>";
                std::lock_guard<std::mutex> lock(g_mutex);
                g_weaken.push_back(frame);
                return "ok";
            }
            if (command == "clear")
            {
                uint32_t frame = 0;
                if (!(in >> frame))
                    return "error: clear <game frame>";
                std::lock_guard<std::mutex> lock(g_mutex);
                g_weaken.push_back(frame | 0x80000000u);
                return "ok";
            }
            if (command == "down")
            {
                uint32_t frame = 0;
                int way = 0;
                if (!(in >> frame))
                    return "error: down <game frame> [way 0..3]";
                in >> way;
                std::lock_guard<std::mutex> lock(g_mutex);
                g_down.emplace_back(frame, way);
                return "ok";
            }
            if (command == "place")
            {
                Place p{};
                p.yaw = 1e9f;
                if (!(in >> p.frame >> p.player >> p.x >> p.z) || (p.player != 1 && p.player != 2))
                    return "error: place <game frame> <1|2> <x> <z> [yaw]";
                in >> p.yaw;
                std::lock_guard<std::mutex> lock(g_mutex);
                g_places.push_back(p);
                return "ok";
            }
            if (command == "nohitblur")
            {
                uint32_t frame = 0;
                int on = 1;
                if (!(in >> frame >> on))
                    return "error: nohitblur <game frame> <0|1>";
                std::lock_guard<std::mutex> lock(g_mutex);
                g_noHitBlur.emplace_back(frame, on);
                return "ok";
            }
            if (command == "onp2")
            {
                uint32_t frame = 0;
                int on = 1;
                if (!(in >> frame >> on))
                    return "error: onp2 <game frame> <0|1>";
                std::lock_guard<std::mutex> lock(g_mutex);
                g_onP2.emplace_back(frame, on);
                return "ok";
            }
            if (command == "closeup")
            {
                uint32_t frame = 0, frames = 180;
                int player = 0;
                if (!(in >> frame >> player) || (player != 1 && player != 2))
                    return "error: closeup <game frame> <1|2> [frames]";
                in >> frames;
                std::lock_guard<std::mutex> lock(g_mutex);
                g_closeUps.push_back({frame, player, frames});
                return "ok";
            }
            if (command == "quit")
            {
                g_quit.store(true);
                return "ok";
            }
            if (command == "dump") // dump <file> <game frame>: all of RAM once GameWork's frame count reaches it
            {
                std::string path;
                uint32_t frame = 0;
                in >> path >> frame;
                if (path.empty())
                    return "error: dump <file> <game frame>";
                std::lock_guard<std::mutex> lock(g_mutex);
                g_dumps.emplace_back(frame, path);
                return "ok";
            }
            return "error: unknown command " + command;
        }

        void serve(Sock client)
        {
            std::string buffer;
            char chunk[1024];
            for (;;)
            {
                const int got = recv(client, chunk, sizeof(chunk), 0);
                if (got <= 0)
                    return;
                buffer.append(chunk, static_cast<size_t>(got));
                size_t end;
                while ((end = buffer.find('\n')) != std::string::npos)
                {
                    std::string line = buffer.substr(0, end);
                    buffer.erase(0, end + 1);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    if (line.empty())
                        continue;
                    const std::string reply = answer(line) + "\n";
                    if (send(client, reply.data(), static_cast<int>(reply.size()), 0) <= 0)
                        return;
                }
            }
        }
    }

    void install()
    {
        const char *value = std::getenv("KAMITE_TEST_PORT");
        if (!value || !*value)
            return;
        const int port = std::atoi(value);
#if defined(_WIN32)
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        Sock listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // this PC only
        if (listener == kNoSock || bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
            listen(listener, 4) != 0)
        {
            KM_ERROR(Game, "test control: cannot open 127.0.0.1:" << port);
            if (listener != kNoSock)
                closeSock(listener);
            return;
        }
        KM_INFO(Game, "test control: listening on 127.0.0.1:" << port);
        std::thread([listener] {
            for (;;)
            {
                const Sock client = accept(listener, nullptr, nullptr);
                if (client == kNoSock)
                    return;
                std::thread([client] {
                    serve(client);
                    closeSock(client);
                }).detach();
            }
        }).detach();
    }

    void onFrame(uint8_t *rdram, PS2Runtime *runtime)
    {
        g_rdram.store(rdram);
        if (g_quit.exchange(false) && runtime)
            runtime->requestStop();
        {
            // GameWork's frame count is in the state, so both netplay machines dump the same game frame.
            const uint32_t frame = ram32(rdram, game::GameWork::kAddress + game::GameWork::kFrameCount);
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto it = g_dumps.begin(); it != g_dumps.end();)
                if (frame >= it->first)
                {
                    if (FILE *f = std::fopen(it->second.c_str(), "wb"))
                    {
                        std::fwrite(rdram, 1, kRamMask + 1u, f);
                        std::fclose(f);
                    }
                    KM_INFO(Game, "test control: RAM at game frame " << frame << " in " << it->second);
                    it = g_dumps.erase(it);
                }
                else
                    ++it;
            for (auto it = g_down.begin(); it != g_down.end();)
                if (frame >= it->first)
                {
                    const uint32_t p1 = coop::player1Object() ? coop::player1Object() : ram32(rdram, game::GameWork::kAddress + game::GameWork::kPlayerObj);
                    const auto pos = [rdram](uint32_t obj, int axis) {
                        float v;
                        std::memcpy(&v, rdram + ((ram32(rdram, obj + 0xF0u) + 4u * static_cast<uint32_t>(axis)) & kRamMask), 4);
                        return v;
                    };
                    uint32_t best = 0;
                    float bestD = 1e9f;
                    uint32_t slot = ram32(rdram, 0x5864F0u + 0x500u) & kRamMask;
                    for (int guard = 0; p1 && guard < 64 && slot >= 0x100000u; ++guard)
                    {
                        const uint32_t em = ram32(rdram, slot + 8u) & kRamMask;
                        slot = ram32(rdram, slot + 4u) & kRamMask;
                        if (em < 0x100000u || em + 0x600u > kRamMask)
                            continue;
                        uint16_t kind;
                        int16_t hp;
                        std::memcpy(&kind, rdram + em + 0x2FEu, 2);
                        std::memcpy(&hp, rdram + em + 0x54Au, 2);
                        if (kind < 0x200u || kind >= 0x280u || hp <= 0)
                            continue;
                        const float dx = pos(em, 0) - pos(p1, 0), dz = pos(em, 2) - pos(p1, 2), d = dx * dx + dz * dz;
                        if (d < bestD)
                            best = em, bestD = d;
                    }
                    if (best)
                    {
                        // In front of the players (1 m ahead of their midpoint along P1's facing), so both are offered it.
                        const uint32_t p2 = coop::player2Object();
                        float yaw;
                        std::memcpy(&yaw, rdram + p1 + 0x104u, 4);
                        const bool mid = p2 && (it->second < 4 || it->second == 8); // ways 4..7: from player 1 alone
                        const float mx = mid ? (pos(p1, 0) + pos(p2, 0)) / 2.0f : pos(p1, 0), mz = mid ? (pos(p1, 2) + pos(p2, 2)) / 2.0f : pos(p1, 2);
                        const float a = yaw + static_cast<float>(it->second) * 1.5707964f; // which way "ahead" is: tried in turn
                        const float r = it->second == 8 ? 0.0f : 1.0f; // way 8: right between the two players
                        float at[3] = {mx + r * std::sin(a), pos(p1, 1), mz + r * std::cos(a)};
                        if (it->second == 9 && p2) // way 9: player 2 put 1.2 m beside player 1 (+x), the enemy between them
                        {
                            const float p2at[3] = {pos(p1, 0) + 1.2f, pos(p1, 1), pos(p1, 2)};
                            std::memcpy(rdram + (ram32(rdram, p2 + 0xF0u) & kRamMask), p2at, 12);
                            at[0] = pos(p1, 0) + 0.6f, at[1] = pos(p1, 1), at[2] = pos(p1, 2);
                        }
                        std::memcpy(rdram + (ram32(rdram, best + 0xF0u) & kRamMask), at, 12);
                        float yaw2 = 0.0f;
                        if (p2)
                            std::memcpy(&yaw2, rdram + p2 + 0x104u, 4);
                        KM_INFO(Game, "test control: p1 (" << pos(p1, 0) << ", " << pos(p1, 2) << ") yaw " << yaw << ", p2 (" << (p2 ? pos(p2, 0) : 0.0f)
                                                           << ", " << (p2 ? pos(p2, 2) : 0.0f) << ") yaw " << yaw2 << ", enemy to (" << at[0] << ", " << at[2] << ")");
                        g_downEnemy = best;
                        g_downUntil = frame + 300u;
                    }
                    KM_INFO(Game, "test control: enemy 0x" << std::hex << best << std::dec << " down at game frame " << frame << ", way " << it->second << " (was "
                                                           << std::sqrt(bestD) << " m from player 1)");
                    it = g_down.erase(it);
                }
                else
                    ++it;
            if (g_downEnemy && frame >= g_downUntil)
                g_downEnemy = 0;
            coop::testHoldDown(g_downEnemy);
            for (auto it = g_places.begin(); it != g_places.end();)
                if (frame >= it->frame)
                {
                    coop::testPlace(it->player, it->x, it->z, it->yaw);
                    KM_INFO(Game, "test control: player " << it->player << " placed at (" << it->x << ", " << it->z << ") at game frame " << frame);
                    it = g_places.erase(it);
                }
                else
                    ++it;
            for (auto it = g_noHitBlur.begin(); it != g_noHitBlur.end();)
                if (frame >= it->first)
                {
                    // DBG_NO_HIT_BLUR (GameWork +0x590 bit 0x800): cEmManage_setBigHitEff makes no effect 0xF
                    const uint32_t word = game::GameWork::kAddress + game::Dbg::word(1);
                    uint32_t v = ram32(rdram, word);
                    v = it->second ? (v | game::Dbg::kNoHitBlur) : (v & ~game::Dbg::kNoHitBlur);
                    std::memcpy(rdram + word, &v, 4);
                    KM_INFO(Game, "test control: no hit blur " << (it->second ? "on" : "off") << " at game frame " << frame);
                    it = g_noHitBlur.erase(it);
                }
                else
                    ++it;
            for (auto it = g_onP2.begin(); it != g_onP2.end();)
                if (frame >= it->first)
                {
                    coop::testEnemiesOnP2(it->second != 0);
                    KM_INFO(Game, "test control: enemies on player 2 " << (it->second ? "on" : "off") << " at game frame " << frame);
                    it = g_onP2.erase(it);
                }
                else
                    ++it;
            for (auto it = g_closeUps.begin(); it != g_closeUps.end();)
                if (frame >= it->frame)
                {
                    coop::testCloseUp(it->player, it->frames);
                    KM_INFO(Game, "test control: close-up on player " << it->player << " at game frame " << frame << " for " << it->frames << " frames");
                    it = g_closeUps.erase(it);
                }
                else
                    ++it;
            for (auto it = g_weaken.begin(); it != g_weaken.end();)
                if (frame >= (*it & 0x7FFFFFFFu))
                {
                    const bool clear = (*it & 0x80000000u) != 0u; // clear: 0 hp for all but the enemy nearest player 1
                    uint32_t keep = 0;
                    if (clear)
                    {
                        const uint32_t p1 = coop::player1Object();
                        float best = 1e9f;
                        for (uint32_t s = ram32(rdram, 0x5864F0u + 0x500u) & kRamMask, guard = 0; p1 && guard < 64 && s >= 0x100000u; ++guard)
                        {
                            const uint32_t em = ram32(rdram, s + 8u) & kRamMask;
                            s = ram32(rdram, s + 4u) & kRamMask;
                            if (em < 0x100000u || em + 0x600u > kRamMask)
                                continue;
                            float a[3], b[3];
                            std::memcpy(a, rdram + (ram32(rdram, em + 0xF0u) & kRamMask), 12);
                            std::memcpy(b, rdram + (ram32(rdram, p1 + 0xF0u) & kRamMask), 12);
                            const float d = (a[0] - b[0]) * (a[0] - b[0]) + (a[2] - b[2]) * (a[2] - b[2]);
                            uint16_t kind;
                            std::memcpy(&kind, rdram + em + 0x2FEu, 2);
                            if (kind >= 0x200u && kind < 0x280u && d < best)
                                best = d, keep = em;
                        }
                    }
                    // The enemy list netplay's digest walks: slot list at 0x5864F0 + 0x500, kinds 0x200..0x27F, hp +0x54A.
                    int count = 0;
                    uint32_t slot = ram32(rdram, 0x5864F0u + 0x500u) & kRamMask;
                    for (int guard = 0; guard < 64 && slot >= 0x100000u; ++guard)
                    {
                        const uint32_t em = ram32(rdram, slot + 8u) & kRamMask;
                        slot = ram32(rdram, slot + 4u) & kRamMask;
                        if (em < 0x100000u || em + 0x600u > kRamMask)
                            continue;
                        uint16_t kind, hp;
                        std::memcpy(&kind, rdram + em + 0x2FEu, 2);
                        std::memcpy(&hp, rdram + em + 0x54Au, 2);
                        if (kind < 0x200u || kind >= 0x280u || static_cast<int16_t>(hp) <= (clear ? 0 : 1) || em == keep)
                            continue;
                        hp = clear ? 0u : 1u;
                        std::memcpy(rdram + em + 0x54Au, &hp, 2);
                        ++count;
                    }
                    KM_INFO(Game, "test control: " << count << " enemies to " << (clear ? 0 : 1) << " hp at game frame " << frame);
                    it = g_weaken.erase(it);
                }
                else
                    ++it;
        }
        const uint32_t p1 = coop::player1Object(); // 0 before co-op has seen a player
        g_p1Object.store(p1 ? p1 : ram32(rdram, game::GameWork::kAddress + game::GameWork::kPlayerObj));
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_frames;
        for (Held &held : g_pad)
            if (held.on && held.frames != 0u && --held.frames == 0u)
            {
                held.state = {}; // the hold is over: a neutral pad (release gives the controller back)
                held.state.connected = true;
            }
        g_cv.notify_all();
    }

    void padTap(uint32_t port, ps2x::iop::PadInputState &state)
    {
        if (port > 1u)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_pad[port].on)
            state = g_pad[port].state;
    }
}
