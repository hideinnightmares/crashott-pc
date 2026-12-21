#pragma once

// Direct online rendezvous (UDP hole-punching) and relay transport ("CMR1" protocol).
//
// Enables hosting and joining directly with a 6-character Crockford Base32 room code (XXX-XXX)
// without exposing the host's IP address, opening router ports, or using a VPN — including behind
// strict CGNAT / mobile networks.
//
// How it integrates cleanly with mp_lobby and mp_net:
//   - Relayed / hole-punched peers are addressed using virtual IPv4 addresses in 127.254.0.0/16
//     (VIRTUAL_NET | peerId, port VIRTUAL_PORT). Host is always peerId 0 (127.254.0.0:47810).
//   - Outbound packets to a virtual address route via mp::relay::SendToVirtual:
//       * Direct UDP if P2P hole-punching succeeded for that peer (zero relay latency/bandwidth);
//       * Otherwise wrapped in CMR1 FWD through the relay server (works immediately behind CGNAT).
//   - Inbound packets in mp_net.cpp's IoLoop pass through mp::relay::OnPacket:
//       * CMR1 control packets (CREATED, JOINED, PEER_JOIN, PUNCH, ...) are consumed internally;
//       * CMR1 FWD packets unwrap the payload and rewrite the sender to VirtualIp(peerId);
//       * Direct packets from a verified hole-punched peer rewrite the sender to VirtualIp(peerId)
//         so mp_lobby and mp_net never lose track of a peer across Relay <-> P2P transitions.
//
// Configuration:
//   CRASH_MP_RELAY=<host[:port]>   overrides [multiplayer] relay in settings.toml ("0" / "off" disables)
//   CRASH_MP_RELAY_ONLY=1          disables P2P hole-punching (keeps traffic strictly on the relay)

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mp::relay
{
    constexpr uint32_t MAGIC = 0x434D5231u;          // "CMR1"
    constexpr uint32_t VIRTUAL_NET = 0x7FFE0000u;    // 127.254.0.0/16
    constexpr int VIRTUAL_PORT = 47810;
    constexpr int DEFAULT_PORT = 47820;

    enum class State { Off, Resolving, Connecting, Connected, Failed };
    enum class Error { None, NotConfigured, DnsFailed, Timeout, RoomNotFound, RoomFull };
    enum class InboundResult { PassThrough, Consumed, Rewritten };

    inline bool IsVirtual(uint32_t ip) { return (ip & 0xFFFF0000u) == VIRTUAL_NET; }
    inline uint32_t VirtualIp(uint16_t peerId) { return VIRTUAL_NET | uint32_t(peerId); }
    inline uint32_t HostVirtualIp() { return VirtualIp(0); }

    // Effective relay server address ("host:port"), empty if disabled / unconfigured.
    std::string ServerConfig();
    bool Configured();

    // Validates and normalizes a 6-character room code ("XXX-XXX" or "XXXXXX") to 6 uppercase
    // Crockford Base32 characters ("XXXXXX"). Returns false for 7/10-char IP codes or IPv4 strings.
    bool NormalizeRoomCode(const std::string& input, std::string& clean6);
    std::string FormatRoomCode(const std::string& clean6);  // "XXX-XXX"

    // Host / Client lifecycle (called by mp_lobby.cpp).
    bool OpenHost(uint32_t localIp, int localPort);
    bool OpenClient(const std::string& clean6, uint32_t localIp, int localPort);
    void Close();

    State GetState();
    Error LastError();
    std::string RoomCode();  // "XXX-XXX" when active, empty otherwise
    bool AnyDirectPeer();    // true if at least one peer is currently upgraded to direct P2P UDP
    bool IsPeerDirect(uint32_t virtualIp);

    // Transport hooks called by mp_net.cpp (I/O thread and any sender thread).
    void SendToVirtual(uint32_t virtualIp, const void* data, size_t size);
    InboundResult OnPacket(uint32_t fromIp, int fromPort, const uint8_t* data, size_t size,
                           uint32_t& outVirtualIp, int& outVirtualPort, std::vector<uint8_t>& outPayload);
    void IoTick();
}
