// See net_udp.h. One I/O thread receives, acknowledges, sends again what was lost and keeps the relay and the direct
// path alive; write() and read() only queue and take bytes.
#include "kamite/net_udp.h"
#include "kamite/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace kamite::netplay::udp
{
    namespace
    {
#if defined(_WIN32)
        using Sock = SOCKET;
        constexpr Sock kNoSock = INVALID_SOCKET;
#else
        using Sock = int;
        constexpr Sock kNoSock = -1;
#endif
        using Clock = std::chrono::steady_clock;
        using std::chrono::milliseconds;

        constexpr uint32_t kRelayMagic = 0x52524847u; // "GHRR", as in relay.cpp
        constexpr uint32_t kMagic = 0x44524847u;      // "GHRD": ours, inside the relay's packets or direct
        enum Op : uint8_t { R_REGISTER = 1, R_REGISTERED, R_TO_HOST, R_FROM_CLIENT, R_TO_CLIENT, R_FROM_HOST, R_ERROR, R_INTRO = 10, R_PEER };
        enum Kind : uint8_t { kHello = 1, kData, kAck, kPunch, kPunchAck, kPing, kBye };
#pragma pack(push, 1)
        struct RelayHeader { uint32_t magic; uint8_t op; uint32_t room; uint32_t client; };
        struct Endpoint { uint32_t ip; uint16_t port; }; // network byte order
        struct PeerInfo { uint64_t token; Endpoint pub; Endpoint local; };
        // kData: a = sequence. kAck: a = the next sequence wanted, b | c << 32 = which of the 64 after it arrived.
        struct Head { uint32_t magic; uint64_t token; uint8_t kind; uint32_t a, b, c; };
#pragma pack(pop)
        constexpr size_t kSegment = 1150; // bytes of stream per packet: below any path's MTU with the relay's header
        constexpr double kMaxWindow = 2048.0;
        constexpr size_t kMaxQueued = 8192; // write() waits beyond this many segments not yet acknowledged

        struct Segment
        {
            std::string bytes;
            Clock::time_point sent{}; // epoch: not sent yet
            bool again = false, acked = false;
        };

        Sock g_sock = kNoSock;
        sockaddr_in g_relay{};
        Endpoint g_localAt{};
        bool g_host = false;
        uint32_t g_room = 0, g_client = 0; // host: player 2's id at the relay

        std::mutex g_m;
        std::condition_variable g_cv;
        bool g_up = false, g_dead = false, g_registered = false;
        uint64_t g_token = 0;
        sockaddr_in g_cand[2]{};
        int g_cands = 0;
        bool g_direct = false;
        sockaddr_in g_directAt{};
        Clock::time_point g_punchUntil{}, g_lastDirect{}, g_lastHeard{}, g_lastSentDirect{}, g_lastPunch{}, g_lastKeep{},
            g_lastRegister{}, g_lastIntro{}, g_lastHello{}, g_lastLoss{};

        std::map<uint32_t, Segment> g_out;
        uint32_t g_nextSeq = 0;
        double g_cwnd = 32.0, g_srtt = 0.1;
        uint32_t g_expect = 0;
        std::map<uint32_t, std::string> g_early;
        std::string g_in;
        size_t g_inAt = 0;
        bool g_ackDue = false;
        bool g_ioRunning = false; // ioLoop (detached); a second open waits until it has stopped (g_m)
        bool g_taken = false;

        // A new link on the same socket (open again after one died): the host keeps its address at the relay, and with
        // it its room code (a new socket's register is refused while the old address was heard in the last 10 s).
        void resetLink()
        {
            g_up = g_dead = g_registered = g_direct = g_ackDue = false;
            g_token = 0;
            g_cands = 0;
            g_client = 0;
            g_punchUntil = g_lastDirect = g_lastHeard = g_lastSentDirect = g_lastPunch = g_lastKeep = g_lastRegister =
                g_lastIntro = g_lastHello = g_lastLoss = Clock::time_point{};
            g_out.clear();
            g_nextSeq = 0;
            g_cwnd = 32.0;
            g_srtt = 0.1;
            g_expect = 0;
            g_early.clear();
            g_in.clear();
            g_inAt = 0;
        }

        bool same(const sockaddr_in &x, const sockaddr_in &y)
        {
            return x.sin_addr.s_addr == y.sin_addr.s_addr && x.sin_port == y.sin_port;
        }
        std::string text(const sockaddr_in &at)
        {
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &at.sin_addr, ip, sizeof(ip));
            return std::string(ip) + ":" + std::to_string(ntohs(at.sin_port));
        }

        // KAMITE_NET_NOPUNCH=1: always through the relay. KAMITE_NET_TEST_LOSS=<percent>: drops that share of what we
        // send (a test of the resending).
        const bool kNoPunch = [] { const char *v = std::getenv("KAMITE_NET_NOPUNCH"); return v && *v && *v != '0'; }();
        const int kTestLoss = [] { const char *v = std::getenv("KAMITE_NET_TEST_LOSS"); return v ? std::atoi(v) : 0; }();

        void sendRaw(const sockaddr_in &to, const void *data, size_t size)
        {
            if (kTestLoss > 0 && std::rand() % 100 < kTestLoss)
                return;
            sendto(g_sock, static_cast<const char *>(data), static_cast<int>(size), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
        }
        void sendRelay(uint8_t op, const void *payload, size_t size)
        {
            char buffer[2048];
            const RelayHeader head{kRelayMagic, op, g_room, g_client};
            std::memcpy(buffer, &head, sizeof(head));
            std::memcpy(buffer + sizeof(head), payload, size);
            sendRaw(g_relay, buffer, sizeof(head) + size);
        }
        // To player 2 / the host: direct when that works, else through the relay.
        void sendPeer(Kind kind, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, const std::string *payload = nullptr)
        {
            char buffer[sizeof(Head) + kSegment];
            const Head head{kMagic, g_token, kind, a, b, c};
            std::memcpy(buffer, &head, sizeof(head));
            size_t size = sizeof(head);
            if (payload)
            {
                std::memcpy(buffer + size, payload->data(), payload->size());
                size += payload->size();
            }
            if (g_direct)
            {
                sendRaw(g_directAt, buffer, size);
                g_lastSentDirect = Clock::now();
            }
            else
                sendRelay(g_host ? R_TO_CLIENT : R_TO_HOST, buffer, size);
        }

        double rto() { return std::clamp(2.0 * g_srtt + 0.05, 0.1, 1.0); }

        // Sends what the window allows of the queued segments.
        void flush()
        {
            if (!g_up)
                return;
            const uint32_t base = g_out.empty() ? g_nextSeq : g_out.begin()->first;
            for (auto &[seq, segment] : g_out)
            {
                if (seq - base >= static_cast<uint32_t>(g_cwnd))
                    break;
                if (segment.sent == Clock::time_point{})
                {
                    segment.sent = Clock::now();
                    sendPeer(kData, seq, 0, 0, &segment.bytes);
                }
            }
        }

        void adopt(const sockaddr_in &at)
        {
            if (g_direct && same(at, g_directAt))
                return;
            g_direct = true;
            g_directAt = at;
            g_lastDirect = Clock::now();
            KM_INFO(Game, "netplay: direct connection (" << text(at) << ")");
        }

        void onGame(const uint8_t *data, size_t size)
        {
            Head head;
            if (size < sizeof(head))
                return;
            std::memcpy(&head, data, sizeof(head));
            if (head.magic != kMagic)
                return;
            const auto now = Clock::now();
            g_lastHeard = now;
            const uint8_t *payload = data + sizeof(head);
            const size_t payloadSize = size - sizeof(head);
            switch (head.kind)
            {
            case kHello:
                if (g_host)
                    sendPeer(kHello); // player 2 says hello until it hears one
                if (!g_up)
                {
                    g_up = true;
                    KM_INFO(Game, "netplay: " << (g_host ? "player 2 is in the room" : "the host answered"));
                    g_cv.notify_all();
                }
                break;
            case kData:
            {
                const uint32_t seq = head.a;
                if (seq - g_expect < 8192u)
                    g_early.emplace(seq, std::string(reinterpret_cast<const char *>(payload), payloadSize));
                for (auto it = g_early.find(g_expect); it != g_early.end(); it = g_early.find(g_expect))
                {
                    g_in += it->second;
                    g_early.erase(it);
                    ++g_expect;
                }
                g_ackDue = true;
                g_cv.notify_all();
                break;
            }
            case kAck:
            {
                // Round trips only from segments just arrived (not resent, not waiting behind a gap): the last one the
                // cumulative ack covers, and each newly selectively acknowledged one.
                const auto sample = [now](const Segment &segment) {
                    if (!segment.again && !segment.acked && segment.sent != Clock::time_point{})
                        g_srtt = 0.875 * g_srtt + 0.125 * std::chrono::duration<double>(now - segment.sent).count();
                };
                size_t acked = 0;
                if (auto last = g_out.find(head.a - 1u); last != g_out.end())
                    sample(last->second);
                while (!g_out.empty() && g_out.begin()->first - head.a > 0x80000000u) // before head.a, wrapping
                {
                    g_out.erase(g_out.begin());
                    ++acked;
                }
                const uint64_t mask = head.b | static_cast<uint64_t>(head.c) << 32;
                int highest = -1;
                for (int i = 0; i < 64; ++i)
                    if (mask >> i & 1u)
                        if (auto it = g_out.find(head.a + 1u + static_cast<uint32_t>(i)); it != g_out.end())
                        {
                            sample(it->second);
                            it->second.acked = true;
                            highest = i;
                        }
                // A gap below what arrived was lost: sent again now (once a round trip), not after the timeout.
                const auto roundTrip = std::chrono::duration<double>(g_srtt * 1.25);
                bool lost = false;
                for (int i = -1; i < highest; ++i)
                    if (auto it = g_out.find(head.a + 1u + static_cast<uint32_t>(i)); it != g_out.end() && !it->second.acked &&
                                                                                      it->second.sent != Clock::time_point{} && now - it->second.sent > roundTrip)
                    {
                        it->second.sent = now;
                        it->second.again = true;
                        sendPeer(kData, it->first, 0, 0, &it->second.bytes);
                        lost = true;
                    }
                if (lost && now - g_lastLoss > roundTrip)
                {
                    g_lastLoss = now;
                    g_cwnd = std::max(16.0, g_cwnd * 0.7);
                }
                // Slow start up to 256 packets in flight, then one more per round trip.
                g_cwnd = std::min(kMaxWindow, g_cwnd < 256.0 ? g_cwnd + static_cast<double>(acked) : g_cwnd + static_cast<double>(acked) / g_cwnd);
                flush();
                g_cv.notify_all();
                break;
            }
            case kBye: // the other machine's game closed: the link is gone now, not after 20 s of silence
                if (g_up && !g_dead)
                {
                    KM_INFO(Game, "netplay: the other machine closed its game");
                    g_dead = true;
                    g_cv.notify_all();
                }
                break;
            default:
                break;
            }
        }

        void onPacket(const sockaddr_in &from, const uint8_t *data, size_t size)
        {
            RelayHeader relay;
            if (same(from, g_relay) && size >= sizeof(relay) && (std::memcpy(&relay, data, sizeof(relay)), relay.magic == kRelayMagic))
            {
                const uint8_t *payload = data + sizeof(relay);
                const size_t payloadSize = size - sizeof(relay);
                switch (relay.op)
                {
                case R_REGISTERED:
                    if (g_host && (!g_registered || g_room != relay.room))
                    {
                        KM_INFO(Game, "netplay: room " << relay.room << " is open on the relay; player 2 joins with that code");
                        g_room = relay.room;
                        g_registered = true;
                    }
                    break;
                case R_ERROR:
                {
                    const std::string why(reinterpret_cast<const char *>(payload), strnlen(reinterpret_cast<const char *>(payload), payloadSize));
                    static std::string last;
                    if (why != last)
                        KM_INFO(Game, "netplay: relay: " << why);
                    last = why;
                    if (g_host && !g_up && why.find("in use") != std::string::npos)
                    {
                        g_taken = true;
                        g_dead = true;
                        g_cv.notify_all();
                    }
                    break;
                }
                case R_PEER:
                    if (payloadSize >= sizeof(PeerInfo) && (!g_host || g_client == 0 || g_client == relay.client))
                    {
                        PeerInfo peer;
                        std::memcpy(&peer, payload, sizeof(peer));
                        if (g_host)
                            g_client = relay.client;
                        g_token = peer.token;
                        g_cands = 0;
                        for (const Endpoint &e : {peer.pub, peer.local})
                            if (e.ip != 0)
                            {
                                sockaddr_in &at = g_cand[g_cands++];
                                at = {};
                                at.sin_family = AF_INET;
                                at.sin_addr.s_addr = e.ip;
                                at.sin_port = e.port;
                            }
                        if (!g_direct)
                            g_punchUntil = Clock::now() + std::chrono::seconds(5);
                    }
                    break;
                case R_FROM_CLIENT:
                    if (g_host && (g_client == 0 || g_client == relay.client))
                    {
                        g_client = relay.client;
                        onGame(payload, payloadSize);
                    }
                    break;
                case R_FROM_HOST:
                    if (!g_host)
                        onGame(payload, payloadSize);
                    break;
                default:
                    break;
                }
                return;
            }
            Head head;
            if (g_token == 0 || size < sizeof(head))
                return;
            std::memcpy(&head, data, sizeof(head));
            if (head.magic != kMagic || head.token != g_token)
                return;
            if (head.kind == kPunch)
            {
                const Head reply{kMagic, g_token, kPunchAck, 0, 0, 0};
                sendRaw(from, &reply, sizeof(reply));
            }
            if (head.kind == kPunch || head.kind == kPunchAck)
                adopt(from);
            if (g_direct && same(from, g_directAt))
                g_lastDirect = Clock::now();
            onGame(data, size);
        }

        // Timers: the relay's registration and introduction, punching, keep-alives, the direct path's loss, resends.
        void tick()
        {
            const auto now = Clock::now();
            if (g_host && now - g_lastRegister > std::chrono::seconds(2))
            {
                g_lastRegister = now;
                sendRelay(R_REGISTER, &g_localAt, sizeof(g_localAt));
            }
            if (!g_host && g_token == 0 && now - g_lastIntro > std::chrono::seconds(2))
            {
                g_lastIntro = now;
                sendRelay(R_INTRO, &g_localAt, sizeof(g_localAt));
            }
            if (!g_host && !g_up && now - g_lastHello > milliseconds(250))
            {
                g_lastHello = now;
                sendPeer(kHello);
            }
            if (!kNoPunch && !g_direct && now < g_punchUntil && now - g_lastPunch > milliseconds(100))
            {
                g_lastPunch = now;
                const Head punch{kMagic, g_token, kPunch, 0, 0, 0};
                for (int i = 0; i < g_cands; ++i)
                    sendRaw(g_cand[i], &punch, sizeof(punch));
            }
            if (g_direct && now - g_lastDirect > std::chrono::seconds(3))
            {
                g_direct = false;
                KM_INFO(Game, "netplay: the direct connection went silent; back on the relay");
            }
            if (g_up && g_direct && now - g_lastSentDirect > milliseconds(500))
                sendPeer(kPing);
            // Player 2 is known to the relay only while it sends there: every 10 s, so the relay stays a fallback.
            if (!g_host && g_up && now - g_lastKeep > std::chrono::seconds(10))
            {
                g_lastKeep = now;
                const Head ping{kMagic, g_token, kPing, 0, 0, 0};
                sendRelay(R_TO_HOST, &ping, sizeof(ping));
            }
            const auto wait = std::chrono::duration<double>(rto());
            bool lost = false;
            for (auto &[seq, segment] : g_out)
                if (!segment.acked && segment.sent != Clock::time_point{} && now - segment.sent > wait)
                {
                    segment.sent = now;
                    segment.again = true;
                    sendPeer(kData, seq, 0, 0, &segment.bytes);
                    lost = true;
                }
            if (lost && now - g_lastLoss > wait)
            {
                g_lastLoss = now;
                g_cwnd = std::max(16.0, g_cwnd * 0.7);
            }
            flush();
            if (g_up && now - g_lastHeard > std::chrono::seconds(20))
            {
                KM_ERROR(Game, "netplay: nothing heard from the other machine for 20 s");
                g_dead = true;
                g_cv.notify_all();
            }
        }

        void ioLoop()
        {
            std::vector<uint8_t> buffer(4096);
            while (true)
            {
                fd_set read;
                FD_ZERO(&read);
                FD_SET(g_sock, &read);
                timeval wait{0, 5000};
                select(static_cast<int>(g_sock + 1), &read, nullptr, nullptr, &wait);
                std::lock_guard<std::mutex> lock(g_m);
                for (int i = 0; i < 512; ++i)
                {
                    sockaddr_in from{};
                    socklen_t length = sizeof(from);
                    const int n = recvfrom(g_sock, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                           reinterpret_cast<sockaddr *>(&from), &length);
                    if (n <= 0)
                        break;
                    onPacket(from, buffer.data(), static_cast<size_t>(n));
                }
                if (g_ackDue)
                {
                    g_ackDue = false;
                    uint64_t mask = 0;
                    for (int i = 0; i < 64; ++i)
                        if (g_early.count(g_expect + 1u + static_cast<uint32_t>(i)))
                            mask |= uint64_t{1} << i;
                    sendPeer(kAck, g_expect, static_cast<uint32_t>(mask), static_cast<uint32_t>(mask >> 32));
                }
                tick();
                if (g_dead)
                {
                    g_ioRunning = false;
                    g_cv.notify_all();
                    return;
                }
            }
        }

        bool resolve(const std::string &spec, sockaddr_in &out)
        {
            std::string name = spec, port = "7779";
            if (const size_t colon = spec.rfind(':'); colon != std::string::npos)
            {
                name = spec.substr(0, colon);
                port = spec.substr(colon + 1);
            }
            addrinfo hints{}, *found = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(name.c_str(), port.c_str(), &hints, &found) != 0 || !found)
                return false;
            std::memcpy(&out, found->ai_addr, sizeof(out));
            freeaddrinfo(found);
            return true;
        }
    }

    bool openSocket(bool host, const std::string &relay, uint32_t room); // the first open: socket, LAN address

    bool open(bool host, const std::string &relay, uint32_t room, int timeoutSeconds)
    {
        if (g_sock != kNoSock) // again (the host after player 2 left): the same socket, a fresh link
        {
            std::unique_lock<std::mutex> lock(g_m);
            g_dead = true;
            g_cv.notify_all();
            g_cv.wait(lock, [] { return !g_ioRunning; });
            resetLink();
            g_host = host;
            g_room = room;
            g_lastHeard = Clock::now();
        }
        else if (!openSocket(host, relay, room))
            return false;
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_ioRunning = true;
        }
        std::thread(ioLoop).detach();
        KM_INFO(Game, "netplay: " << (host ? "host on" : "joining") << " the relay " << relay << ", room " << room);
        std::unique_lock<std::mutex> lock(g_m);
        const auto until = Clock::now() + std::chrono::seconds(timeoutSeconds);
        while (!g_up && !g_dead)
            if (host || timeoutSeconds <= 0)
                g_cv.wait(lock);
            else if (g_cv.wait_until(lock, until) == std::cv_status::timeout)
                break;
        if (!g_up)
            g_dead = true;
        flush();
        return g_up;
    }

    bool openSocket(bool host, const std::string &relay, uint32_t room)
    {
        if (!resolve(relay, g_relay))
        {
            KM_ERROR(Game, "netplay: cannot resolve the relay " << relay);
            return false;
        }
        g_host = host;
        g_room = room;
        g_sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in any{};
        any.sin_family = AF_INET;
        if (g_sock == kNoSock || ::bind(g_sock, reinterpret_cast<sockaddr *>(&any), sizeof(any)) != 0)
        {
            KM_ERROR(Game, "netplay: cannot open a UDP socket");
            return false;
        }
        int bytes = 8 << 20;
        setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&bytes), sizeof(bytes));
        setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&bytes), sizeof(bytes));
#if defined(_WIN32)
        u_long nonBlocking = 1;
        ioctlsocket(g_sock, FIONBIO, &nonBlocking);
        BOOL report = FALSE; // a punch to a closed port's ICMP answer must not stop the receiving
        DWORD returned = 0;
        WSAIoctl(g_sock, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
#else
        fcntl(g_sock, F_SETFL, fcntl(g_sock, F_GETFL, 0) | O_NONBLOCK);
#endif
        // Our LAN address for the relay to pass on: the interface that reaches the relay, and our port.
        sockaddr_in self{};
        socklen_t length = sizeof(self);
        getsockname(g_sock, reinterpret_cast<sockaddr *>(&self), &length);
        g_localAt.port = self.sin_port;
        if (const Sock probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); probe != kNoSock)
        {
            sockaddr_in via{};
            length = sizeof(via);
            if (::connect(probe, reinterpret_cast<const sockaddr *>(&g_relay), sizeof(g_relay)) == 0 &&
                getsockname(probe, reinterpret_cast<sockaddr *>(&via), &length) == 0)
                g_localAt.ip = via.sin_addr.s_addr;
#if defined(_WIN32)
            closesocket(probe);
#else
            close(probe);
#endif
        }
        g_lastHeard = Clock::now();
        return true;
    }

    void bye()
    {
        // try_lock: endProcess also runs from the crash handler, maybe with g_m held by the thread that crashed.
        std::unique_lock<std::mutex> lock(g_m, std::try_to_lock);
        if (!lock.owns_lock())
            return;
        if (!g_up || g_dead || g_sock == kNoSock)
            return;
        for (int i = 0; i < 3; ++i) // UDP: three, in case one is lost
            sendPeer(kBye);
    }

    bool roomTaken()
    {
        std::lock_guard<std::mutex> lock(g_m);
        return g_taken;
    }

    bool write(const void *data, size_t size)
    {
        const char *p = static_cast<const char *>(data);
        std::unique_lock<std::mutex> lock(g_m);
        while (size)
        {
            g_cv.wait(lock, [] { return g_dead || g_out.size() < kMaxQueued; });
            if (g_dead)
                return false;
            const size_t n = std::min(size, kSegment);
            g_out[g_nextSeq++].bytes.assign(p, n);
            p += n;
            size -= n;
        }
        flush();
        return true;
    }

    bool read(void *data, size_t size)
    {
        std::unique_lock<std::mutex> lock(g_m);
        g_cv.wait(lock, [size] { return g_dead || g_in.size() - g_inAt >= size; });
        if (g_in.size() - g_inAt < size)
            return false;
        std::memcpy(data, g_in.data() + g_inAt, size);
        g_inAt += size;
        if (g_inAt > (1u << 20) && g_inAt * 2 > g_in.size())
        {
            g_in.erase(0, g_inAt);
            g_inAt = 0;
        }
        return true;
    }
}
