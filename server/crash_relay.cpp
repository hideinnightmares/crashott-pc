// Lightweight UDP rendezvous (NAT hole-punching) and relay server for CrashRecomp.
//
// Wire protocol: "CMR1" (big-endian, matching runtime/online/mp_relay.h):
//   CREATE        (1) Host -> Server:   magic(4) type(1) host_token(4) local_ip(4) local_port(2) pref_code(6)
//   CREATED       (2) Server -> Host:   magic(4) type(1) host_token(4) room_code(6) ext_ip(4) ext_port(2)
//   JOIN          (3) Client -> Server: magic(4) type(1) client_token(4) room_code(6) local_ip(4) local_port(2)
//   JOINED        (4) Server -> Client: magic(4) type(1) client_token(4) peer_id(2) host_ext(6) host_local(6)
//   JOIN_ERR      (5) Server -> Client: magic(4) type(1) client_token(4) reason(1)
//   PEER_JOIN     (6) Server -> Host:   magic(4) type(1) host_token(4) peer_id(2) client_ext(6) client_local(6)
//   KEEPALIVE     (7) Peer -> Server:   magic(4) type(1) token(4) room_code(6)
//   KEEPALIVE_ACK (8) Server -> Peer:   magic(4) type(1) token(4)
//   FWD           (9) Peer -> Server:   magic(4) type(1) sender_token(4) target_peer_id(2) payload(...)
//                     Server -> Peer:   magic(4) type(1) source_peer_id(2) payload(...)
//   CLOSE        (10) Peer -> Server:   magic(4) type(1) token(4) room_code(6)
//
// Build (Windows llvm-mingw):
//   clang++ -std=c++20 -O2 -static server/crash_relay.cpp -lws2_32 -o build/crash_relay.exe
// Build (Linux):
//   g++ -std=c++20 -O2 server/crash_relay.cpp -o crash_relay

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static void CloseSocket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t INVALID_SOCKET = -1;
static void CloseSocket(socket_t s) { close(s); }
#endif

namespace
{
    constexpr uint8_t MAGIC[4] = { 'C', 'M', 'R', '1' };
    constexpr char ALPHABET[33] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

    enum MsgType : uint8_t
    {
        MSG_CREATE = 1,
        MSG_CREATED = 2,
        MSG_JOIN = 3,
        MSG_JOINED = 4,
        MSG_JOIN_ERR = 5,
        MSG_PEER_JOIN = 6,
        MSG_KEEPALIVE = 7,
        MSG_KEEPALIVE_ACK = 8,
        MSG_FWD = 9,
        MSG_CLOSE = 10,
    };

    constexpr uint8_t ERR_NOT_FOUND = 1;
    constexpr uint8_t ERR_FULL = 2;

    constexpr size_t MAX_ROOMS = 1024;
    constexpr size_t MAX_PEERS_PER_ROOM = 16;
    constexpr uint64_t ROOM_TTL_MS = 30000;
    constexpr uint64_t PEER_TTL_MS = 30000;
    constexpr uint32_t MAX_PKTS_PER_IP_PER_SEC = 1600;

    uint64_t NowMs()
    {
        using namespace std::chrono;
        return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    }

    uint16_t Get16(const uint8_t* p) { return uint16_t(uint16_t(p[0]) << 8 | p[1]); }
    uint32_t Get32(const uint8_t* p)
    {
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
    }
    void Put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
    void Put32(uint8_t* p, uint32_t v)
    {
        p[0] = uint8_t(v >> 24);
        p[1] = uint8_t(v >> 16);
        p[2] = uint8_t(v >> 8);
        p[3] = uint8_t(v);
    }

    std::string Dotted(uint32_t ip)
    {
        char buf[24];
        snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
        return buf;
    }

    std::string FormatCode(const std::string& code)
    {
        return code.size() == 6 ? code.substr(0, 3) + "-" + code.substr(3, 3) : code;
    }

    bool NormalizeCode(const uint8_t* raw, std::string& out)
    {
        out.clear();
        out.reserve(6);
        for (int i = 0; i < 6; ++i)
        {
            char c = char(std::toupper(raw[i]));
            if (c == 'O') c = '0';
            else if (c == 'I' || c == 'L') c = '1';
            if (!c || !std::strchr(ALPHABET, c))
                return false;
            out.push_back(c);
        }
        return true;
    }

    struct Endpoint
    {
        uint32_t extIp = 0;
        uint16_t extPort = 0;
        uint32_t localIp = 0;
        uint16_t localPort = 0;
    };

    struct Peer
    {
        uint16_t id = 0;
        uint32_t token = 0;
        Endpoint ep;
        uint64_t lastSeen = 0;
    };

    struct Room
    {
        std::string code;
        uint32_t hostToken = 0;
        Endpoint host;
        uint64_t hostSeen = 0;
        uint16_t nextPeerId = 1;
        std::unordered_map<uint16_t, Peer> peers;
    };

    struct DelayedPacket
    {
        uint64_t sendAt = 0;
        uint32_t ip = 0;
        uint16_t port = 0;
        std::vector<uint8_t> data;
    };

    uint32_t g_simLatencyMs = 0;  // optional one-way delay for testing real internet RTT (2x = RTT)
    uint32_t g_simLossPct = 0;    // optional random drop percentage (0..50) for testing packet loss
    std::deque<DelayedPacket> g_delayQueue;
    std::mt19937 g_simRng{ 0xC0A54123u };

    void SendUdpNow(socket_t sock, uint32_t ip, uint16_t port, const void* data, size_t size)
    {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(ip);
        to.sin_port = htons(port);
        sendto(sock, static_cast<const char*>(data), int(size), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }

    void FlushDelayed(socket_t sock, uint64_t now)
    {
        while (!g_delayQueue.empty() && g_delayQueue.front().sendAt <= now)
        {
            const DelayedPacket& p = g_delayQueue.front();
            SendUdpNow(sock, p.ip, p.port, p.data.data(), p.data.size());
            g_delayQueue.pop_front();
        }
    }

    void SendUdp(socket_t sock, uint32_t ip, uint16_t port, const void* data, size_t size)
    {
        if (g_simLossPct > 0 && (g_simRng() % 100u) < g_simLossPct)
            return;
        if (g_simLatencyMs > 0)
        {
            uint64_t sendAt = NowMs() + g_simLatencyMs;
            const uint8_t* bytes = static_cast<const uint8_t*>(data);
            g_delayQueue.push_back({ sendAt, ip, port, std::vector<uint8_t>(bytes, bytes + size) });
            return;
        }
        SendUdpNow(sock, ip, port, data, size);
    }

    struct RelayServer
    {
        std::unordered_map<std::string, Room> rooms;
        std::unordered_map<uint32_t, std::string> hostByToken;
        std::unordered_map<uint32_t, std::pair<std::string, uint16_t>> peerByToken;
        std::mt19937_64 rng{ std::random_device{}() ^ NowMs() };
        uint64_t rateSec = 0;
        std::unordered_map<uint32_t, uint32_t> rateCounts;
        uint64_t lastGc = 0;
        std::vector<uint8_t> fwdBuf;

        std::string GenerateCode()
        {
            for (int attempt = 0; attempt < 256; ++attempt)
            {
                uint64_t v = rng();
                std::string code(6, '0');
                for (int i = 0; i < 6; ++i)
                {
                    code[i] = ALPHABET[v & 31];
                    v >>= 5;
                }
                if (rooms.find(code) == rooms.end())
                    return code;
            }
            return "000000";
        }

        bool AllowRate(uint32_t ip, uint64_t now)
        {
            uint64_t sec = now / 1000;
            if (sec != rateSec)
            {
                rateSec = sec;
                rateCounts.clear();
            }
            return ++rateCounts[ip] <= MAX_PKTS_PER_IP_PER_SEC;
        }

        void RemoveRoom(const std::string& code, const char* reason)
        {
            auto it = rooms.find(code);
            if (it == rooms.end())
                return;
            hostByToken.erase(it->second.hostToken);
            for (const auto& [id, p] : it->second.peers)
                peerByToken.erase(p.token);
            rooms.erase(it);
            printf("[relay] room %s closed (%s, %zu active rooms)\n", FormatCode(code).c_str(), reason, rooms.size());
            fflush(stdout);
        }

        void Gc(uint64_t now)
        {
            if (now - lastGc < 5000)
                return;
            lastGc = now;
            std::vector<std::string> expiredRooms;
            for (const auto& [code, room] : rooms)
                if (now - room.hostSeen > ROOM_TTL_MS)
                    expiredRooms.push_back(code);
            for (const auto& code : expiredRooms)
                RemoveRoom(code, "expired");

            for (auto& [code, room] : rooms)
            {
                std::vector<std::pair<uint16_t, uint32_t>> expiredPeers;
                for (const auto& [id, p] : room.peers)
                    if (now - p.lastSeen > PEER_TTL_MS)
                        expiredPeers.push_back({ id, p.token });
                for (auto [id, tok] : expiredPeers)
                {
                    room.peers.erase(id);
                    peerByToken.erase(tok);
                    printf("[relay] room %s peer %u timed out (%zu peers left)\n", FormatCode(code).c_str(), id, room.peers.size());
                    fflush(stdout);
                }
            }
        }

        void SendJoinErr(socket_t sock, uint32_t ip, uint16_t port, uint32_t token, uint8_t reason)
        {
            uint8_t out[10];
            memcpy(out, MAGIC, 4);
            out[4] = MSG_JOIN_ERR;
            Put32(out + 5, token);
            out[9] = reason;
            SendUdp(sock, ip, port, out, sizeof(out));
        }

        void OnCreate(socket_t sock, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, uint64_t now)
        {
            if (len < 21)
                return;
            uint32_t hostToken = Get32(data + 5);
            if (!hostToken)
                return;
            uint32_t localIp = Get32(data + 9);
            uint16_t localPort = Get16(data + 13);

            std::string code;
            auto hit = hostByToken.find(hostToken);
            if (hit != hostByToken.end() && rooms.count(hit->second))
            {
                code = hit->second;
                Room& r = rooms[code];
                r.host = { ip, port, localIp, localPort };
                r.hostSeen = now;
            }
            else
            {
                if (rooms.size() >= MAX_ROOMS)
                    return;
                std::string pref;
                if (NormalizeCode(data + 15, pref) && !rooms.count(pref))
                    code = pref;
                else
                    code = GenerateCode();
                Room r;
                r.code = code;
                r.hostToken = hostToken;
                r.host = { ip, port, localIp, localPort };
                r.hostSeen = now;
                rooms[code] = std::move(r);
                hostByToken[hostToken] = code;
                printf("[relay] room %s created by %s:%u (lan %s:%u, %zu active rooms)\n",
                       FormatCode(code).c_str(), Dotted(ip).c_str(), port, Dotted(localIp).c_str(), localPort, rooms.size());
                fflush(stdout);
            }

            uint8_t reply[21];
            memcpy(reply, MAGIC, 4);
            reply[4] = MSG_CREATED;
            Put32(reply + 5, hostToken);
            memcpy(reply + 9, code.data(), 6);
            Put32(reply + 15, ip);
            Put16(reply + 19, port);
            SendUdp(sock, ip, port, reply, sizeof(reply));
        }

        void OnJoin(socket_t sock, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, uint64_t now)
        {
            if (len < 21)
                return;
            uint32_t clientToken = Get32(data + 5);
            if (!clientToken)
                return;
            std::string code;
            if (!NormalizeCode(data + 9, code))
            {
                SendJoinErr(sock, ip, port, clientToken, ERR_NOT_FOUND);
                return;
            }
            auto rit = rooms.find(code);
            if (rit == rooms.end())
            {
                SendJoinErr(sock, ip, port, clientToken, ERR_NOT_FOUND);
                return;
            }
            Room& room = rit->second;
            uint32_t localIp = Get32(data + 15);
            uint16_t localPort = Get16(data + 19);

            uint16_t peerId = 0;
            for (auto& [id, p] : room.peers)
            {
                if (p.token == clientToken)
                {
                    p.ep = { ip, port, localIp, localPort };
                    p.lastSeen = now;
                    peerId = id;
                    break;
                }
            }
            if (!peerId)
            {
                if (room.peers.size() >= MAX_PEERS_PER_ROOM)
                {
                    SendJoinErr(sock, ip, port, clientToken, ERR_FULL);
                    return;
                }
                peerId = room.nextPeerId;
                while (peerId == 0 || room.peers.count(peerId))
                    peerId = uint16_t(peerId + 1) ? uint16_t(peerId + 1) : 1;
                room.nextPeerId = uint16_t(peerId + 1) ? uint16_t(peerId + 1) : 1;
                room.peers[peerId] = { peerId, clientToken, { ip, port, localIp, localPort }, now };
                peerByToken[clientToken] = { code, peerId };
                printf("[relay] room %s peer %u joined from %s:%u (lan %s:%u)\n",
                       FormatCode(code).c_str(), peerId, Dotted(ip).c_str(), port, Dotted(localIp).c_str(), localPort);
                fflush(stdout);
            }

            uint8_t joined[23];
            memcpy(joined, MAGIC, 4);
            joined[4] = MSG_JOINED;
            Put32(joined + 5, clientToken);
            Put16(joined + 9, peerId);
            Put32(joined + 11, room.host.extIp);
            Put16(joined + 15, room.host.extPort);
            Put32(joined + 17, room.host.localIp);
            Put16(joined + 21, room.host.localPort);
            SendUdp(sock, ip, port, joined, sizeof(joined));

            uint8_t notify[23];
            memcpy(notify, MAGIC, 4);
            notify[4] = MSG_PEER_JOIN;
            Put32(notify + 5, room.hostToken);
            Put16(notify + 9, peerId);
            Put32(notify + 11, ip);
            Put16(notify + 15, port);
            Put32(notify + 17, localIp);
            Put16(notify + 21, localPort);
            SendUdp(sock, room.host.extIp, room.host.extPort, notify, sizeof(notify));
        }

        void OnKeepalive(socket_t sock, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, uint64_t now)
        {
            if (len < 15)
                return;
            uint32_t token = Get32(data + 5);
            std::string code;
            if (!NormalizeCode(data + 9, code))
                return;
            auto rit = rooms.find(code);
            if (rit == rooms.end())
                return;
            Room& room = rit->second;
            bool matched = false;
            if (room.hostToken == token)
            {
                room.host.extIp = ip;
                room.host.extPort = port;
                room.hostSeen = now;
                matched = true;
            }
            else if (auto pit = peerByToken.find(token); pit != peerByToken.end() && pit->second.first == code)
            {
                if (auto p = room.peers.find(pit->second.second); p != room.peers.end() && p->second.token == token)
                {
                    p->second.ep.extIp = ip;
                    p->second.ep.extPort = port;
                    p->second.lastSeen = now;
                    matched = true;
                }
            }
            if (matched)
            {
                uint8_t ack[9];
                memcpy(ack, MAGIC, 4);
                ack[4] = MSG_KEEPALIVE_ACK;
                Put32(ack + 5, token);
                SendUdp(sock, ip, port, ack, sizeof(ack));
            }
        }

        void OnFwd(socket_t sock, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, uint64_t now)
        {
            if (len <= 11 || len > 1450)
                return;
            uint32_t token = Get32(data + 5);
            uint16_t targetPeer = Get16(data + 9);
            const uint8_t* payload = data + 11;
            size_t payloadLen = len - 11;

            if (auto hit = hostByToken.find(token); hit != hostByToken.end())
            {
                auto rit = rooms.find(hit->second);
                if (rit == rooms.end())
                    return;
                Room& room = rit->second;
                room.host.extIp = ip;
                room.host.extPort = port;
                room.hostSeen = now;
                auto pit = room.peers.find(targetPeer);
                if (pit == room.peers.end())
                    return;
                fwdBuf.resize(7 + payloadLen);
                memcpy(fwdBuf.data(), MAGIC, 4);
                fwdBuf[4] = MSG_FWD;
                Put16(fwdBuf.data() + 5, 0);
                memcpy(fwdBuf.data() + 7, payload, payloadLen);
                SendUdp(sock, pit->second.ep.extIp, pit->second.ep.extPort, fwdBuf.data(), fwdBuf.size());
                return;
            }

            if (targetPeer == 0)
            {
                auto pit = peerByToken.find(token);
                if (pit == peerByToken.end())
                    return;
                auto rit = rooms.find(pit->second.first);
                if (rit == rooms.end())
                    return;
                Room& room = rit->second;
                auto p = room.peers.find(pit->second.second);
                if (p == room.peers.end())
                    return;
                p->second.ep.extIp = ip;
                p->second.ep.extPort = port;
                p->second.lastSeen = now;
                fwdBuf.resize(7 + payloadLen);
                memcpy(fwdBuf.data(), MAGIC, 4);
                fwdBuf[4] = MSG_FWD;
                Put16(fwdBuf.data() + 5, p->second.id);
                memcpy(fwdBuf.data() + 7, payload, payloadLen);
                SendUdp(sock, room.host.extIp, room.host.extPort, fwdBuf.data(), fwdBuf.size());
            }
        }

        void OnClose(const uint8_t* data, size_t len)
        {
            if (len < 15)
                return;
            uint32_t token = Get32(data + 5);
            std::string code;
            if (!NormalizeCode(data + 9, code))
                return;
            if (auto hit = hostByToken.find(token); hit != hostByToken.end() && hit->second == code)
            {
                RemoveRoom(code, "host closed");
            }
            else if (auto pit = peerByToken.find(token); pit != peerByToken.end() && pit->second.first == code)
            {
                uint16_t id = pit->second.second;
                peerByToken.erase(pit);
                if (auto rit = rooms.find(code); rit != rooms.end())
                {
                    rit->second.peers.erase(id);
                    printf("[relay] room %s peer %u left (%zu peers left)\n",
                           FormatCode(code).c_str(), id, rit->second.peers.size());
                    fflush(stdout);
                }
            }
        }

        void Handle(socket_t sock, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, uint64_t now)
        {
            if (len < 5 || memcmp(data, MAGIC, 4) != 0)
                return;
            if (!AllowRate(ip, now))
                return;
            switch (data[4])
            {
            case MSG_CREATE:    OnCreate(sock, ip, port, data, len, now); break;
            case MSG_JOIN:      OnJoin(sock, ip, port, data, len, now); break;
            case MSG_KEEPALIVE: OnKeepalive(sock, ip, port, data, len, now); break;
            case MSG_FWD:       OnFwd(sock, ip, port, data, len, now); break;
            case MSG_CLOSE:     OnClose(data, len); break;
            default: break;
            }
        }
    };
}

int main(int argc, char** argv)
{
    uint16_t port = 47820;
    std::string bindIp = "0.0.0.0";
    if (const char* envPort = getenv("RELAY_PORT"); envPort && *envPort)
        port = uint16_t(atoi(envPort));
    if (const char* envBind = getenv("RELAY_BIND"); envBind && *envBind)
        bindIp = envBind;

    for (int i = 1; i < argc; ++i)
    {
        if ((!strcmp(argv[i], "--port") || !strcmp(argv[i], "-p")) && i + 1 < argc)
            port = uint16_t(atoi(argv[++i]));
        else if ((!strcmp(argv[i], "--bind") || !strcmp(argv[i], "-b")) && i + 1 < argc)
            bindIp = argv[++i];
        else if (!strcmp(argv[i], "--latency-ms") && i + 1 < argc)
            g_simLatencyMs = uint32_t(std::clamp(atoi(argv[++i]), 0, 1000));
        else if (!strcmp(argv[i], "--loss-pct") && i + 1 < argc)
            g_simLossPct = uint32_t(std::clamp(atoi(argv[++i]), 0, 50));
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
        {
            printf("Usage: crash_relay [--bind 0.0.0.0] [--port 47820] [--latency-ms 0] [--loss-pct 0]\n");
            return 0;
        }
    }

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "[relay] WSAStartup failed\n");
        return 1;
    }
#endif

    socket_t sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET)
    {
        fprintf(stderr, "[relay] failed to open UDP socket\n");
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1)
    {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(bindIp.c_str(), nullptr, &hints, &res) == 0 && res)
        {
            addr.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
            freeaddrinfo(res);
        }
        else
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        fprintf(stderr, "[relay] failed to bind UDP %s:%u\n", bindIp.c_str(), port);
        CloseSocket(sock);
        return 1;
    }

    printf("[relay] listening on UDP %s:%u (protocol CMR1%s)\n", bindIp.c_str(), port,
           (g_simLatencyMs || g_simLossPct) ? ", net-sim active" : "");
    if (g_simLatencyMs || g_simLossPct)
        printf("[relay] simulated one-way latency=%u ms (~%u ms RTT), loss=%u%%\n",
               g_simLatencyMs, g_simLatencyMs * 2, g_simLossPct);
    fflush(stdout);

    RelayServer server;
    uint8_t buf[2048];
    for (;;)
    {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        timeval tv{ 0, g_simLatencyMs ? 5000 : 500000 };
        if (select(int(sock) + 1, &rfds, nullptr, nullptr, &tv) > 0)
        {
            sockaddr_in from{};
            socklen_t fromLen = sizeof(from);
            int n = int(recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                 reinterpret_cast<sockaddr*>(&from), &fromLen));
            if (n > 0)
            {
                uint64_t now = NowMs();
                server.Handle(sock, ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), buf, size_t(n), now);
                FlushDelayed(sock, now);
                server.Gc(now);
            }
        }
        else
        {
            uint64_t now = NowMs();
            FlushDelayed(sock, now);
            server.Gc(now);
        }
    }
}
