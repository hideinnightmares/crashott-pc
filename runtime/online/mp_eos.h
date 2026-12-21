#pragma once

// Epic Online Services (EOS) P2P & Lobby transport for CrashRecomp online multiplayer.
//
// Provides zero-config, CGNAT-safe 6-letter room codes (XXX-XXX) backed by Epic's free global
// STUN/TURN P2P relay network with anonymous Device ID login (no Epic account required).
//
// Like mp_relay.h, EOS maps every remote EOS_ProductUserId onto virtual IPv4 addresses in
// 127.253.0.0/16 (127.253.0.0 = host, 127.253.0.<peerId> = client) so mp_lobby and mp_net
// work identically over LAN, direct IP, custom UDP relay, or Epic P2P.
//
// The EOS C SDK DLL (EOSSDK-Win64-Shipping.dll / libEOSSDK-Linux-Shipping.so) is loaded
// dynamically at run time when compiled with CRASH_HAVE_EOS=1 (thirdparty/eos/Include/eos_sdk.h).
// Without the SDK or credentials, Available() returns false and CrashRecomp falls back cleanly
// to custom UDP relay / UPnP / LAN.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mp::eos
{
    constexpr uint32_t VIRTUAL_NET = 0x7FFD0000u;  // 127.253.0.0/16
    constexpr uint32_t VIRTUAL_MASK = 0xFFFF0000u;
    constexpr int VIRTUAL_PORT = 47810;

    inline bool IsVirtual(uint32_t ip) { return (ip & VIRTUAL_MASK) == VIRTUAL_NET; }
    inline uint32_t VirtualIp(uint16_t peerId) { return VIRTUAL_NET | uint32_t(peerId); }
    inline uint32_t HostVirtualIp() { return VirtualIp(0); }

    enum class State : uint8_t
    {
        Off,
        Initializing,  // loading DLL + anonymous DeviceID Connect login
        Connecting,    // creating or searching/joining EOS lobby
        Connected,     // room live and P2P ready
        Failed,
    };

    enum class Error : uint8_t
    {
        None,
        NotAvailable,
        InitFailed,
        LoginFailed,
        RoomNotFound,
        RoomFull,
        Timeout,
    };

    // True when compiled with EOS headers, DLL is present, credentials are configured, and CRASH_EOS != "0".
    bool Available();

    // Start hosting a 6-character room via EOS Lobby + P2P.
    bool OpenHost(const std::string& playerName);

    // Join an existing 6-character room via EOS Lobby search + P2P.
    bool OpenClient(const std::string& clean6, const std::string& playerName);

    // Leave/destroy active EOS lobby and close P2P connections (keeps EOS Platform & login warm).
    void Close();

    State GetState();
    Error LastError();
    std::string RoomCode();  // "XXX-XXX" once ready, else empty
    const char* StatusText(bool pt);

    // Outbound virtual packet -> queued to EOS P2P send on IoLoop thread.
    void SendToVirtual(uint32_t virtualIp, const void* data, size_t size);

    // Called from mp_net's IoLoop thread: executes queued commands, ticks EOS Platform, sends & receives P2P.
    void IoTick();

    // Pop one received EOS P2P packet rewritten as (VirtualIp(peerId), VIRTUAL_PORT). False when empty.
    bool PopPacket(uint32_t& outVirtualIp, int& outVirtualPort, std::vector<uint8_t>& outPayload);
}
