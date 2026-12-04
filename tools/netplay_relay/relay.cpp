// Netplay relay for GHR (src/kamite/net_udp.cpp), after the Bomberman 64 recomp fork's relay: forwards UDP packets
// between a host and player 2 when they cannot reach each other directly, and introduces them for hole punching.
// A host registers the room code it was given (KAMITE_NET_ROOM); player 2 sends to the relay with that code. The relay
// never looks into the game's packets.
// Hole punching: player 2 sends R_INTRO; the relay answers both sides with R_PEER (the other's public and LAN address
// and a token), and the two then try to reach each other directly. The relay stays the fallback.
//
// Build: c++ -std=c++17 -O2 relay.cpp -o ghr_relay   (Windows: cl /O2 /EHsc relay.cpp ws2_32.lib /Fe:GHRRelay.exe)
// Run:   ghr_relay [port]   (default 7779, UDP)
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
#endif

namespace {

using clock_type = std::chrono::steady_clock;
constexpr uint32_t RELAY_MAGIC = 0x52524847; // "GHRR", as in net_udp.cpp
enum RelayOp : uint8_t { R_REGISTER = 1, R_REGISTERED, R_TO_HOST, R_FROM_CLIENT, R_TO_CLIENT, R_FROM_HOST, R_ERROR, R_INTRO = 10, R_PEER };
constexpr auto TIMEOUT = std::chrono::seconds(60);
constexpr auto HOST_ALIVE = std::chrono::seconds(10); // a room whose host was heard this recently is taken

#pragma pack(push, 1)
struct RelayHeader { uint32_t magic; uint8_t op; uint32_t room; uint32_t client; };
struct Endpoint { uint32_t ip; uint16_t port; }; // network byte order; R_REGISTER and R_INTRO carry the sender's LAN address
struct PeerInfo { uint64_t token; Endpoint pub; Endpoint local; }; // R_PEER
#pragma pack(pop)

struct Client { sockaddr_in addr; clock_type::time_point seen; uint64_t token = 0; Endpoint local{}; };
struct Room {
    sockaddr_in host;
    clock_type::time_point seen;
    std::map<uint32_t, Client> clients;
    uint32_t next_client = 1;
    Endpoint host_local{};
};

bool same(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

socket_t sock;
std::map<uint32_t, Room> rooms;
std::mt19937 random_codes{ std::random_device{}() };

void send_packet(const sockaddr_in& to, uint8_t op, uint32_t room, uint32_t client, const uint8_t* payload, size_t size) {
    uint8_t buffer[4096];
    if (sizeof(RelayHeader) + size > sizeof(buffer)) return;
    RelayHeader header{ RELAY_MAGIC, op, room, client };
    std::memcpy(buffer, &header, sizeof(header));
    if (size) std::memcpy(buffer + sizeof(header), payload, size);
    sendto(sock, (const char*)buffer, (int)(sizeof(header) + size), 0, (const sockaddr*)&to, sizeof(to));
}

void send_error(const sockaddr_in& to, const char* text) {
    send_packet(to, R_ERROR, 0, 0, (const uint8_t*)text, std::strlen(text) + 1);
}

Endpoint endpoint(const sockaddr_in& addr) {
    return { addr.sin_addr.s_addr, addr.sin_port };
}

// The relay's id of the client at from, a new one for a new address.
uint32_t client_id(Room& room, const sockaddr_in& from, clock_type::time_point now) {
    uint32_t id = 0;
    for (auto& [client_id, client] : room.clients) {
        if (same(client.addr, from)) id = client_id;
    }
    if (id == 0) {
        id = room.next_client++;
        room.clients[id] = Client{ from, now };
    }
    room.clients[id].seen = now;
    return id;
}

void handle(const sockaddr_in& from, const uint8_t* data, size_t size) {
    if (size < sizeof(RelayHeader)) return;
    RelayHeader header;
    std::memcpy(&header, data, sizeof(header));
    if (header.magic != RELAY_MAGIC) return;
    const uint8_t* payload = data + sizeof(header);
    size_t payload_size = size - sizeof(header);
    auto now = clock_type::now();
    switch (header.op) {
    case R_REGISTER: {
        // A host keeps its room by registering again every 2 s. The code is the host's own (0: a random one).
        uint32_t code = header.room;
        auto it = rooms.find(code);
        if (it != rooms.end() && !same(it->second.host, from)) {
            if (now - it->second.seen < HOST_ALIVE) {
                send_error(from, "Room code in use.");
                return;
            }
            rooms.erase(it); // its host is gone: the code is free again
            it = rooms.end();
        }
        if (it == rooms.end()) {
            while (code == 0 || rooms.count(code)) code = 100000 + random_codes() % 900000;
            it = rooms.emplace(code, Room{ from, now, {}, 1 }).first;
            printf("room %u opened\n", code);
        }
        it->second.seen = now;
        if (payload_size >= sizeof(Endpoint)) std::memcpy(&it->second.host_local, payload, sizeof(Endpoint));
        send_packet(from, R_REGISTERED, it->first, 0, nullptr, 0);
        return;
    }
    case R_TO_HOST: {
        auto it = rooms.find(header.room);
        if (it == rooms.end()) {
            send_error(from, "Room not found.");
            return;
        }
        Room& room = it->second;
        uint32_t id = client_id(room, from, now);
        send_packet(room.host, R_FROM_CLIENT, header.room, id, payload, payload_size);
        return;
    }
    case R_INTRO: {
        auto it = rooms.find(header.room);
        if (it == rooms.end()) {
            send_error(from, "Room not found.");
            return;
        }
        Room& room = it->second;
        uint32_t id = client_id(room, from, now);
        Client& client = room.clients[id];
        if (client.token == 0) client.token = ((uint64_t)random_codes() << 32 | random_codes()) | 1;
        if (payload_size >= sizeof(Endpoint)) std::memcpy(&client.local, payload, sizeof(Endpoint));
        PeerInfo to_client{ client.token, endpoint(room.host), room.host_local };
        PeerInfo to_host{ client.token, endpoint(from), client.local };
        send_packet(from, R_PEER, header.room, id, (const uint8_t*)&to_client, sizeof(to_client));
        send_packet(room.host, R_PEER, header.room, id, (const uint8_t*)&to_host, sizeof(to_host));
        return;
    }
    case R_TO_CLIENT: {
        auto it = rooms.find(header.room);
        if (it == rooms.end() || !same(it->second.host, from)) return;
        it->second.seen = now;
        auto client = it->second.clients.find(header.client);
        if (client != it->second.clients.end()) {
            send_packet(client->second.addr, R_FROM_HOST, header.room, 0, payload, payload_size);
        }
        return;
    }
    }
}

void forget_silent() {
    auto now = clock_type::now();
    for (auto it = rooms.begin(); it != rooms.end();) {
        if (now - it->second.seen > TIMEOUT) {
            printf("room %u closed\n", it->first);
            it = rooms.erase(it);
            continue;
        }
        for (auto client = it->second.clients.begin(); client != it->second.clients.end();) {
            client = now - client->second.seen > TIMEOUT ? it->second.clients.erase(client) : std::next(client);
        }
        ++it;
    }
}

} // namespace

int main(int argc, char** argv) {
    uint16_t port = argc > 1 ? (uint16_t)std::atoi(argv[1]) : 7779;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(port);
    if (bind(sock, (const sockaddr*)&local, sizeof(local)) != 0) {
        fprintf(stderr, "cannot open UDP port %u\n", port);
        return 1;
    }
    // A big receive buffer: a save state (tens of MB) may come through in bursts.
    int buffer_size = 8 << 20;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char*)&buffer_size, sizeof(buffer_size));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (const char*)&buffer_size, sizeof(buffer_size));
#ifdef _WIN32
    DWORD timeout = 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    BOOL report = FALSE; // an ICMP "port unreachable" must not stop the receiving
    DWORD returned = 0;
    WSAIoctl(sock, _WSAIOW(IOC_VENDOR, 12), &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
#else
    timeval timeout{ 1, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("GHR netplay relay on UDP port %u\n", port);
    auto last_cleanup = clock_type::now();
    for (;;) {
        uint8_t buffer[4096];
        sockaddr_in from{};
        socklen_t length = sizeof(from);
        int received = recvfrom(sock, (char*)buffer, sizeof(buffer), 0, (sockaddr*)&from, &length);
        if (received > 0) handle(from, buffer, (size_t)received);
        if (clock_type::now() - last_cleanup > std::chrono::seconds(5)) {
            forget_silent();
            last_cleanup = clock_type::now();
        }
    }
}
