// Direct online rendezvous (UDP hole-punching) and relay client (mp_relay.h).

#include "mp_relay.h"
#include "mp.h"
#include "../diagnostics.h"
#include "../settings/settings.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace mp::relay
{
    namespace
    {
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
            MSG_PUNCH = 11,
            MSG_PUNCH_ACK = 12,
        };

        constexpr uint8_t ERR_NOT_FOUND = 1;
        constexpr uint8_t ERR_FULL = 2;

        constexpr uint64_t RETRY_MS = 500;
        constexpr uint64_t CONNECT_TIMEOUT_MS = 8000;
        constexpr uint64_t KEEPALIVE_MS = 5000;
        constexpr uint64_t PUNCH_BURST_INTERVAL_MS = 250;
        constexpr uint64_t PUNCH_BURST_DURATION_MS = 6000;
        constexpr uint64_t PUNCH_KEEPALIVE_MS = 3000;
        constexpr uint64_t DIRECT_TIMEOUT_MS = 6500;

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

        uint32_t Random32()
        {
            static std::mt19937 rng{ std::random_device{}() ^ uint32_t(mp::NowMs()) };
            uint32_t v = 0;
            do
                v = rng();
            while (!v);
            return v;
        }

        bool RelayOnlyMode()
        {
            const char* env = getenv("CRASH_MP_RELAY_ONLY");
            return env && (!strcmp(env, "1") || !strcmp(env, "true"));
        }

        bool ParseHostPort(const std::string& spec, std::string& host, int& port)
        {
            std::string s = spec;
            while (!s.empty() && std::isspace(uint8_t(s.front()))) s.erase(s.begin());
            while (!s.empty() && std::isspace(uint8_t(s.back()))) s.pop_back();
            if (s.empty() || s == "0" || s == "off" || s == "none")
                return false;
            size_t colon = s.rfind(':');
            if (colon != std::string::npos)
            {
                host = s.substr(0, colon);
                port = atoi(s.substr(colon + 1).c_str());
                if (port <= 0 || port > 65535)
                    port = DEFAULT_PORT;
            }
            else
            {
                host = s;
                port = DEFAULT_PORT;
            }
            return !host.empty();
        }

        bool ParseIpv4Literal(const std::string& host, uint32_t& outIp)
        {
            unsigned a, b, c, d;
            char extra = 0;
            if (sscanf(host.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 &&
                a <= 255 && b <= 255 && c <= 255 && d <= 255)
            {
                outIp = (a << 24) | (b << 16) | (c << 8) | d;
                return outIp != 0;
            }
            return false;
        }

        struct PeerState
        {
            uint16_t id = 0;
            uint32_t extIp = 0;
            int extPort = 0;
            uint32_t localIp = 0;
            int localPort = 0;
            // Direct P2P upgrade state:
            uint32_t directIp = 0;
            int directPort = 0;
            bool directKnown = false;   // verified inbound PUNCH / PUNCH_ACK from directIp:directPort
            bool directActive = false;  // safe to send outbound game packets directly
            uint64_t joinedAt = 0;
            uint64_t lastPunchAt = 0;
            uint64_t directSeenAt = 0;
            uint32_t punchNonce = 0;
        };

        struct RelayState
        {
            State state = State::Off;
            Error error = Error::None;
            bool isHost = false;
            uint32_t generation = 0;
            uint32_t token = 0;
            uint16_t myPeerId = 0;  // 0 for host, 1..N for client
            std::string roomCode;   // 6 uppercase Crockford chars
            uint32_t localIp = 0;
            int localPort = 0;
            uint32_t serverIp = 0;
            int serverPort = 0;
            uint64_t startedAt = 0;
            uint64_t lastSendAt = 0;
            uint64_t lastKeepaliveAt = 0;
            std::unordered_map<uint16_t, PeerState> peers;
        };

        std::mutex g_mutex;
        RelayState g_r;

        void BuildCreate(uint8_t out[21], uint32_t token, uint32_t localIp, int localPort, const std::string& pref)
        {
            Put32(out, MAGIC);
            out[4] = MSG_CREATE;
            Put32(out + 5, token);
            Put32(out + 9, localIp);
            Put16(out + 13, uint16_t(localPort));
            memset(out + 15, 0, 6);
            if (pref.size() == 6)
                memcpy(out + 15, pref.data(), 6);
        }

        void BuildJoin(uint8_t out[21], uint32_t token, const std::string& code, uint32_t localIp, int localPort)
        {
            Put32(out, MAGIC);
            out[4] = MSG_JOIN;
            Put32(out + 5, token);
            memcpy(out + 9, code.data(), 6);
            Put32(out + 15, localIp);
            Put16(out + 19, uint16_t(localPort));
        }

        void BuildKeepaliveOrClose(uint8_t out[15], MsgType type, uint32_t token, const std::string& code)
        {
            Put32(out, MAGIC);
            out[4] = type;
            Put32(out + 5, token);
            memcpy(out + 9, code.data(), 6);
        }

        void BuildPunch(uint8_t out[17], MsgType type, const std::string& code, uint16_t senderId, uint32_t nonce)
        {
            Put32(out, MAGIC);
            out[4] = type;
            memcpy(out + 5, code.data(), 6);
            Put16(out + 11, senderId);
            Put32(out + 13, nonce);
        }

        bool StartSession(bool isHost, const std::string& roomCode, uint32_t localIp, int localPort)
        {
            std::string host;
            int port = DEFAULT_PORT;
            if (!ParseHostPort(ServerConfig(), host, port))
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_r = {};
                g_r.state = State::Failed;
                g_r.error = Error::NotConfigured;
                return false;
            }

            uint32_t ipLiteral = 0;
            bool isLiteral = ParseIpv4Literal(host, ipLiteral);

            uint32_t gen = 0;
            uint32_t token = Random32();
            uint64_t now = mp::NowMs();
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                gen = ++g_r.generation;
                g_r = {};
                g_r.generation = gen;
                g_r.isHost = isHost;
                g_r.token = token;
                g_r.myPeerId = 0;
                g_r.roomCode = roomCode;
                g_r.localIp = localIp;
                g_r.localPort = localPort;
                g_r.startedAt = now;
                if (isLiteral)
                {
                    g_r.serverIp = ipLiteral;
                    g_r.serverPort = port;
                    g_r.state = State::Connecting;
                }
                else
                {
                    g_r.serverPort = port;
                    g_r.state = State::Resolving;
                }
            }

            if (isLiteral)
            {
                Log("[relay] %s connecting to %s:%d", isHost ? "host" : "client", Dotted(ipLiteral).c_str(), port);
                // Send first request immediately instead of waiting for the next 50ms tick.
                uint8_t pkt[21];
                if (isHost)
                    BuildCreate(pkt, token, localIp, localPort, roomCode);
                else
                    BuildJoin(pkt, token, roomCode, localIp, localPort);
                mp::net::SendRaw(ipLiteral, port, pkt, sizeof(pkt));
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_r.generation == gen)
                    g_r.lastSendAt = now;
                return true;
            }

            Log("[relay] resolving %s:%d...", host.c_str(), port);
            std::thread([host, port, gen, isHost, token, roomCode, localIp, localPort] {
                addrinfo hints{}, *res = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                char portStr[16];
                snprintf(portStr, sizeof(portStr), "%d", port);
                uint32_t resolved = 0;
                if (getaddrinfo(host.c_str(), portStr, &hints, &res) == 0 && res)
                {
                    resolved = ntohl(reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr);
                    freeaddrinfo(res);
                }
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_r.generation != gen || g_r.state == State::Off)
                    return;
                if (!resolved)
                {
                    g_r.state = State::Failed;
                    g_r.error = Error::DnsFailed;
                    Log("[relay] failed to resolve %s", host.c_str());
                    return;
                }
                g_r.serverIp = resolved;
                g_r.serverPort = port;
                g_r.state = State::Connecting;
                g_r.startedAt = mp::NowMs();
                g_r.lastSendAt = 0;
                Log("[relay] resolved %s -> %s:%d", host.c_str(), Dotted(resolved).c_str(), port);
            }).detach();
            return true;
        }
    }

    std::string ServerConfig()
    {
        if (const char* env = getenv("CRASH_MP_RELAY"))
        {
            std::string v(env);
            if (v == "0" || v == "off" || v == "none")
                return {};
            if (!v.empty())
                return v;
        }
        return settings::Get().mpRelay;
    }

    bool Configured()
    {
        std::string host;
        int port = DEFAULT_PORT;
        return ParseHostPort(ServerConfig(), host, port);
    }

    bool NormalizeRoomCode(const std::string& input, std::string& clean6)
    {
        std::string t;
        for (char c : input)
        {
            if (c == '-' || std::isspace(uint8_t(c)))
                continue;
            if (c == '.' || c == ':')
                return false;  // IPv4 address, not a room code
            char u = char(std::toupper(uint8_t(c)));
            if (u == 'O') u = '0';
            else if (u == 'I' || u == 'L') u = '1';
            if (!strchr(ALPHABET, u))
                return false;
            t.push_back(u);
        }
        if (t.size() != 6)
            return false;
        clean6 = t;
        return true;
    }

    std::string FormatRoomCode(const std::string& clean6)
    {
        return clean6.size() == 6 ? clean6.substr(0, 3) + "-" + clean6.substr(3, 3) : clean6;
    }

    bool OpenHost(uint32_t localIp, int localPort)
    {
        std::string pref;
        if (const char* envCode = getenv("CRASH_MP_ROOM"))
            NormalizeRoomCode(envCode, pref);
        return StartSession(true, pref, localIp, localPort);
    }

    bool OpenClient(const std::string& clean6, uint32_t localIp, int localPort)
    {
        std::string code;
        if (!NormalizeRoomCode(clean6, code))
            return false;
        return StartSession(false, code, localIp, localPort);
    }

    void Close()
    {
        uint32_t serverIp = 0, token = 0;
        int serverPort = 0;
        std::string code;
        bool sendClose = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_r.state == State::Connected && g_r.serverIp && g_r.roomCode.size() == 6)
            {
                serverIp = g_r.serverIp;
                serverPort = g_r.serverPort;
                token = g_r.token;
                code = g_r.roomCode;
                sendClose = true;
            }
            uint32_t gen = g_r.generation + 1;
            g_r = {};
            g_r.generation = gen;
        }
        if (sendClose)
        {
            uint8_t pkt[15];
            BuildKeepaliveOrClose(pkt, MSG_CLOSE, token, code);
            mp::net::SendRaw(serverIp, serverPort, pkt, sizeof(pkt));
            Log("[relay] room %s closed", FormatRoomCode(code).c_str());
        }
    }

    State GetState()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_r.state;
    }

    Error LastError()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_r.error;
    }

    std::string RoomCode()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return (g_r.state == State::Connected || (!g_r.isHost && g_r.state != State::Off)) && g_r.roomCode.size() == 6
                   ? FormatRoomCode(g_r.roomCode)
                   : std::string();
    }

    bool AnyDirectPeer()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& [id, p] : g_r.peers)
            if (p.directActive)
                return true;
        return false;
    }

    bool IsPeerDirect(uint32_t virtualIp)
    {
        if (!IsVirtual(virtualIp))
            return false;
        uint16_t peerId = uint16_t(virtualIp & 0xFFFFu);
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_r.peers.find(peerId);
        return it != g_r.peers.end() && it->second.directActive;
    }

    void SendToVirtual(uint32_t virtualIp, const void* data, size_t size)
    {
        if (!data || !size || size > 1400)
            return;
        uint16_t peerId = uint16_t(virtualIp & 0xFFFFu);
        bool direct = false;
        uint32_t dstIp = 0, token = 0;
        int dstPort = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_r.state != State::Connected || !g_r.serverIp)
                return;
            auto it = g_r.peers.find(peerId);
            if (it != g_r.peers.end() && it->second.directActive && it->second.directIp && it->second.directPort)
            {
                direct = true;
                dstIp = it->second.directIp;
                dstPort = it->second.directPort;
            }
            else
            {
                dstIp = g_r.serverIp;
                dstPort = g_r.serverPort;
                token = g_r.token;
            }
        }
        if (direct)
        {
            mp::net::SendRaw(dstIp, dstPort, data, size);
            return;
        }
        uint8_t buf[1450];
        Put32(buf, MAGIC);
        buf[4] = MSG_FWD;
        Put32(buf + 5, token);
        Put16(buf + 9, peerId);
        memcpy(buf + 11, data, size);
        mp::net::SendRaw(dstIp, dstPort, buf, 11 + size);
    }

    InboundResult OnPacket(uint32_t fromIp, int fromPort, const uint8_t* data, size_t size,
                           uint32_t& outVirtualIp, int& outVirtualPort, std::vector<uint8_t>& outPayload)
    {
        uint64_t now = mp::NowMs();

        // 1. CMR1 control / forwarded packets.
        if (size >= 5 && Get32(data) == MAGIC)
        {
            MsgType type = MsgType(data[4]);

            // P2P hole-punching packets (direct peer <-> peer).
            if (type == MSG_PUNCH || type == MSG_PUNCH_ACK)
            {
                if (size < 17 || RelayOnlyMode())
                    return InboundResult::Consumed;
                uint16_t senderId = Get16(data + 11);
                uint32_t nonce = Get32(data + 13);
                bool sendAck = false;
                uint16_t myId = 0;
                std::string code;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (g_r.state != State::Connected || g_r.roomCode.size() != 6 ||
                        memcmp(data + 5, g_r.roomCode.data(), 6) != 0)
                        return InboundResult::Consumed;
                    auto it = g_r.peers.find(senderId);
                    if (it == g_r.peers.end())
                        return InboundResult::Consumed;
                    PeerState& p = it->second;
                    p.directIp = fromIp;
                    p.directPort = fromPort;
                    p.directKnown = true;
                    p.directSeenAt = now;
                    if (type == MSG_PUNCH)
                    {
                        sendAck = true;
                        myId = g_r.myPeerId;
                        code = g_r.roomCode;
                    }
                    else if (!p.directActive)
                    {
                        p.directActive = true;
                        Log("[relay] peer %u upgraded to direct P2P (%s:%d)", senderId, Dotted(fromIp).c_str(), fromPort);
                    }
                }
                if (sendAck)
                {
                    uint8_t ack[17];
                    BuildPunch(ack, MSG_PUNCH_ACK, code, myId, nonce);
                    mp::net::SendRaw(fromIp, fromPort, ack, sizeof(ack));
                }
                return InboundResult::Consumed;
            }

            // Packets from the configured relay server only.
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_r.state == State::Off || fromIp != g_r.serverIp || fromPort != g_r.serverPort)
                return InboundResult::Consumed;

            if (type == MSG_CREATED && g_r.isHost && size >= 21)
            {
                if (Get32(data + 5) != g_r.token)
                    return InboundResult::Consumed;
                std::string code(reinterpret_cast<const char*>(data + 9), 6);
                uint32_t extIp = Get32(data + 15);
                int extPort = int(Get16(data + 19));
                bool first = g_r.state != State::Connected;
                g_r.roomCode = code;
                g_r.state = State::Connected;
                g_r.error = Error::None;
                g_r.lastKeepaliveAt = now;
                if (first)
                    Log("[relay] room %s ready (observed %s:%d)", FormatRoomCode(code).c_str(), Dotted(extIp).c_str(), extPort);
                return InboundResult::Consumed;
            }

            if (type == MSG_JOINED && !g_r.isHost && size >= 23)
            {
                if (Get32(data + 5) != g_r.token)
                    return InboundResult::Consumed;
                g_r.myPeerId = Get16(data + 9);
                PeerState& host = g_r.peers[0];
                host.id = 0;
                host.extIp = Get32(data + 11);
                host.extPort = int(Get16(data + 15));
                host.localIp = Get32(data + 17);
                host.localPort = int(Get16(data + 21));
                if (!host.joinedAt)
                    host.joinedAt = now;
                if (!host.punchNonce)
                    host.punchNonce = Random32();
                bool first = g_r.state != State::Connected;
                g_r.state = State::Connected;
                g_r.error = Error::None;
                g_r.lastKeepaliveAt = now;
                if (first)
                    Log("[relay] joined room %s as peer %u (host ext %s:%d, lan %s:%d)",
                        FormatRoomCode(g_r.roomCode).c_str(), g_r.myPeerId,
                        Dotted(host.extIp).c_str(), host.extPort,
                        Dotted(host.localIp).c_str(), host.localPort);
                return InboundResult::Consumed;
            }

            if (type == MSG_JOIN_ERR && !g_r.isHost && size >= 10)
            {
                if (Get32(data + 5) != g_r.token)
                    return InboundResult::Consumed;
                uint8_t reason = data[9];
                g_r.state = State::Failed;
                g_r.error = reason == ERR_FULL ? Error::RoomFull : Error::RoomNotFound;
                Log("[relay] join room %s failed (%s)", FormatRoomCode(g_r.roomCode).c_str(),
                    reason == ERR_FULL ? "room full" : "room not found");
                return InboundResult::Consumed;
            }

            if (type == MSG_PEER_JOIN && g_r.isHost && size >= 23)
            {
                if (Get32(data + 5) != g_r.token)
                    return InboundResult::Consumed;
                uint16_t peerId = Get16(data + 9);
                if (!peerId)
                    return InboundResult::Consumed;
                PeerState& p = g_r.peers[peerId];
                p.id = peerId;
                p.extIp = Get32(data + 11);
                p.extPort = int(Get16(data + 15));
                p.localIp = Get32(data + 17);
                p.localPort = int(Get16(data + 21));
                p.joinedAt = now;
                p.lastPunchAt = 0;
                p.punchNonce = Random32();
                Log("[relay] peer %u joined room %s (ext %s:%d, lan %s:%d)", peerId,
                    FormatRoomCode(g_r.roomCode).c_str(), Dotted(p.extIp).c_str(), p.extPort,
                    Dotted(p.localIp).c_str(), p.localPort);
                return InboundResult::Consumed;
            }

            if (type == MSG_KEEPALIVE_ACK)
                return InboundResult::Consumed;

            if (type == MSG_FWD && g_r.state == State::Connected && size > 7)
            {
                uint16_t srcId = Get16(data + 5);
                if (g_r.isHost && !g_r.peers.count(srcId))
                {
                    PeerState& p = g_r.peers[srcId];
                    p.id = srcId;
                    p.joinedAt = now;
                }
                outVirtualIp = VirtualIp(srcId);
                outVirtualPort = VIRTUAL_PORT;
                outPayload.assign(data + 7, data + size);
                return InboundResult::Rewritten;
            }

            return InboundResult::Consumed;
        }

        // 2. Non-CMR1 packet arriving directly from a hole-punched peer: rewrite sender to VirtualIp(peerId)
        // so mp_lobby and mp_net see one seamless address across Relay <-> Direct P2P transitions.
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_r.state == State::Connected)
            {
                for (auto& [id, p] : g_r.peers)
                {
                    if (p.directKnown && p.directIp == fromIp && p.directPort == fromPort)
                    {
                        p.directSeenAt = now;
                        if (!p.directActive && !RelayOnlyMode())
                        {
                            p.directActive = true;
                            Log("[relay] peer %u active on direct P2P (%s:%d)", id, Dotted(fromIp).c_str(), fromPort);
                        }
                        outVirtualIp = VirtualIp(id);
                        outVirtualPort = VIRTUAL_PORT;
                        outPayload.assign(data, data + size);
                        return InboundResult::Rewritten;
                    }
                }
            }
        }

        return InboundResult::PassThrough;
    }

    void IoTick()
    {
        uint64_t now = mp::NowMs();
        struct OutPacket
        {
            uint32_t ip;
            int port;
            uint8_t data[24];
            size_t size;
        };
        std::vector<OutPacket> sends;
        bool relayOnly = RelayOnlyMode();

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_r.state == State::Off || g_r.state == State::Resolving || g_r.state == State::Failed || !g_r.serverIp)
                return;

            if (g_r.state == State::Connecting)
            {
                if (now - g_r.startedAt > CONNECT_TIMEOUT_MS)
                {
                    g_r.state = State::Failed;
                    g_r.error = Error::Timeout;
                    Log("[relay] timed out reaching relay server %s:%d", Dotted(g_r.serverIp).c_str(), g_r.serverPort);
                    return;
                }
                if (!g_r.lastSendAt || now - g_r.lastSendAt >= RETRY_MS)
                {
                    g_r.lastSendAt = now;
                    OutPacket pkt{ g_r.serverIp, g_r.serverPort, {}, 21 };
                    if (g_r.isHost)
                        BuildCreate(pkt.data, g_r.token, g_r.localIp, g_r.localPort, g_r.roomCode);
                    else
                        BuildJoin(pkt.data, g_r.token, g_r.roomCode, g_r.localIp, g_r.localPort);
                    sends.push_back(pkt);
                }
                // Release lock before sending.
            }
            else if (g_r.state == State::Connected)
            {
                if (now - g_r.lastKeepaliveAt >= KEEPALIVE_MS && g_r.roomCode.size() == 6)
                {
                    g_r.lastKeepaliveAt = now;
                    OutPacket pkt{ g_r.serverIp, g_r.serverPort, {}, 15 };
                    BuildKeepaliveOrClose(pkt.data, MSG_KEEPALIVE, g_r.token, g_r.roomCode);
                    sends.push_back(pkt);
                }

                if (!relayOnly && g_r.roomCode.size() == 6)
                {
                    for (auto& [id, p] : g_r.peers)
                    {
                        if (p.directActive && now - p.directSeenAt > DIRECT_TIMEOUT_MS)
                        {
                            p.directActive = false;
                            Log("[relay] peer %u direct P2P timed out; falling back to relay", id);
                        }
                        bool inBurst = !p.directActive && (now - p.joinedAt <= PUNCH_BURST_DURATION_MS);
                        uint64_t interval = inBurst ? PUNCH_BURST_INTERVAL_MS : PUNCH_KEEPALIVE_MS;
                        if (!inBurst && !p.directActive)
                            continue;
                        if (p.lastPunchAt && now - p.lastPunchAt < interval)
                            continue;
                        p.lastPunchAt = now;

                        auto queuePunch = [&](uint32_t targetIp, int targetPort) {
                            if (!targetIp || targetPort <= 0)
                                return;
                            OutPacket pkt{ targetIp, targetPort, {}, 17 };
                            BuildPunch(pkt.data, MSG_PUNCH, g_r.roomCode, g_r.myPeerId, p.punchNonce);
                            sends.push_back(pkt);
                        };
                        if (p.directActive && p.directIp && p.directPort)
                        {
                            queuePunch(p.directIp, p.directPort);
                        }
                        else
                        {
                            queuePunch(p.extIp, p.extPort);
                            if (p.localIp && p.localPort && (p.localIp != p.extIp || p.localPort != p.extPort))
                                queuePunch(p.localIp, p.localPort);
                        }
                    }
                }
            }
        }

        for (const OutPacket& pkt : sends)
            mp::net::SendRaw(pkt.ip, pkt.port, pkt.data, pkt.size);
    }
}
