// Online multiplayer prototype, M1: the host -> client actor mirror (docs/internals/multiplayer.md).
//
// CRASH_MP_ROLE=host sends, CRASH_MP_HZ times a second (default 30), one UDP snapshot of the actors
// that changed since the last one (all of them once a second) to CRASH_MP_PEER:CRASH_MP_PORT
// (default 127.0.0.1:47810; the client's port is CRASH_MP_PORT + 1). CRASH_MP_ROLE=client receives
// them and, right after the game's own actor update (CActorManager::vf10), writes each actor's
// transform; CRASH_MP_SUPPRESS=ai,objectives also skips the client's CAIManager / CObjectiveManager
// updates (their state comes from the host).
//
// Actors (CStreamManager, see mp_stream.cpp): every room's actor list (room +344..+348) and the
// global room (sm +36, same layout). An actor is found on the other side by its 64-bit name hash at
// actor +8 (the name given to newActor; the same on both machines). actor +40 = its room,
// actor +44 -> its transform: a 4x4 matrix, rows 0-2 the axes, row 3 (+48) the position.
// Enemies run their own AI on both machines (same objectives, same names, same inputs for the
// players): their positions follow the records; their hitpoints are the host's (Hitpoints below).
//
// Wire record (64 bytes, raw floats; docs/internals/multiplayer.md has the compact layout):
//   u64 name hash, f32 matrix rows 0-3 xyz (48), f32 hitpoints (-1 = none known), u32 flags (bit 0 =
//   player, bit 1 = a player not on foot: joining or riding, its position is not where it plays)
//
// Players (2-8, CRASH_MP_PLAYERS; 5-8 experimental): the host is slot 0, each client its CRASH_MP_SLOT
// (1-7, UDP port + slot). Every machine plays its own slot as player 1 (camera, HUD, controller 0) and
// the other slots on players 2-8 in slot order, all native Crashes on foot from the start (mp_players.cpp). Each
// machine sends player 1's pad (the state the game read, "CMI2" packets: slot, sequence, the 12-byte
// XINPUT_GAMEPAD, its camera's forward and where its player is, on change and at least every 50 ms); the host passes the
// clients' on to the other clients, and each machine gives every remote slot's pad to the controller
// of the player that slot is there. So every machine runs every Crash on the same inputs and the game
// plays the same moves (input mirroring); the local Crash answers at once (local prediction). The
// game walks a player relative to the camera, so a remote left stick is turned from the sender's
// camera to this one's. A player's position is its own machine's: the other machines correct their
// copy to the one sent with its pad, through its physics (TeleportPlayer), when it drifts more than
// CRASH_MP_SNAP (default 1.0) away; nobody corrects its own player (CorrectRemotePlayers). The players
// stay within CRASH_MP_LEASH of each other when it is set (off by default; Leash, UpdateLocalPlayer).

#include "mp.h"
#include "mp_colors.h"
#include "mp_eos.h"
#include "mp_lobby.h"
#include "mp_menu.h"
#include "mp_nat.h"
#include "mp_relay.h"
#include "../diagnostics.h"
#include "../dev/dev_tools.h"
#include "../kernel/xinput_types.h"
#include "../kernel/kernel.h"
#include "../kernel/memory.h"
#include "../kernel/pc_input.h"
#include "../settings/skip_cinematics.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static void CloseSocket(socket_t s) { closesocket(s); }
static bool SetNonBlocking(socket_t s) { u_long on = 1; return ioctlsocket(s, FIONBIO, &on) == 0; }
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t INVALID_SOCKET = -1;
static void CloseSocket(socket_t s) { close(s); }
static bool SetNonBlocking(socket_t s) { return fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK) == 0; }
#endif

extern "C" PPC_FUNC(__imp__sub_82092668);  // CActorManager::vf10 (actors' update)
extern "C" PPC_FUNC(__imp__sub_82099058);  // CAIManager::vf10
extern "C" PPC_FUNC(__imp__sub_8220AC38);  // CObjectiveManager::vf10
extern "C" PPC_FUNC(__imp__sub_82210E78);  // CActionSpawnEnemy constructor
extern "C" PPC_FUNC(__imp__sub_82210F80);  // CActionSpawnEnemy::vf02
extern "C" PPC_FUNC(__imp__sub_822210E0);  // CCharacterObject::~CCharacterObject
extern "C" PPC_FUNC(__imp__sub_8211FD78);  // CJackingBehaviour::AdjustStamina
extern "C" PPC_FUNC(__imp__sub_82120C08);  // CJackingBehaviour::StartJacking(this, titanActor)
extern "C" PPC_FUNC(__imp__sub_82120D40);  // CJackingBehaviour::EndJacking(this, jacker, jacked, sendMsg)
extern "C" PPC_FUNC(__imp__sub_822161A8);  // IsMoveUnlocked(moveId): checks 0x824A8278[0..43]
PPC_EXTERN_FUNC(sub_821212C8);             // CJackingBehaviour: dismount helper -> EndJacking(this, *+32, *+36, 1)
PPC_EXTERN_FUNC(sub_82110448);             // CDamageableBehaviour::AdjustHitpoints(this, f1 = delta, r5 = damager)
PPC_EXTERN_FUNC(sub_82093BE0);             // the damage result message (type 8; +16 kind, +28 actor, +32 param)
PPC_EXTERN_FUNC(sub_82093C48);             // its destructor
PPC_EXTERN_FUNC(sub_82090268);             // CActor: sends a message to its behaviours (actor, message)
PPC_EXTERN_FUNC(sub_820972D0);             // CActionTeleport::CActionTeleport(msg, const Vector*, flags)
PPC_EXTERN_FUNC(sub_82097348);             // its destructor
PPC_EXTERN_FUNC(sub_82145358);             // CPhysicsBehaviour: the teleport message (type 40) handler
PPC_EXTERN_FUNC(sub_82145238);             // CPhysicsBehaviour: type-25 subtype-3 collision-swept soft nudge
PPC_EXTERN_FUNC(sub_821B2950);             // CCameraManager: removes a camera interest (id, actor, behaviour)
PPC_EXTERN_FUNC(sub_8222C2D8);             // character drawable (+348): sets its base palette
PPC_EXTERN_FUNC(sub_82260720);             // resolve the spawn action's locator name

namespace
{
    constexpr uint32_t MAGIC = 0x434D5031;  // "CMP1"
    constexpr uint32_t COOP_RECORD_MAGIC = 0x434D4631;  // "CMF1": snapshots for this client's extra fodder
    constexpr uint32_t COOP_READY_MAGIC = 0x434D4632;   // "CMF2": slot, count, spawned actor IDs
    constexpr size_t MAX_COOP_FODDER = 16;
    constexpr uint32_t INPUT_MAGIC = 0x434D4932;  // "CMI2"
    // A client player's hit on an actor the host mirrors: magic, slot, sequence, the actor's name (2 words), the
    // delta (float), the strength its stage needed there (float, DAMAGEABLE_STRENGTH). Sent twice (UDP); the host
    // keeps the sequences it applied.
    constexpr uint32_t HIT_MAGIC = 0x434D4831;  // "CMH1"
    constexpr size_t HIT_PACKET = 28;
    // Host: a hit took an actor's hitpoints to 0 (a breakable's next stage, a death): magic, sequence, the slot whose
    // machine already has it (or ~0), the actor's name (2 words), the strength its stage needed on the host (float).
    // Sent twice; each client lands it once (LandHit).
    constexpr uint32_t STAGE_MAGIC = 0x434D4231;  // "CMB1"
    constexpr size_t STAGE_PACKET = 24;
    // Titan jacking & stun events ("CMJ1"): magic, slot, sequence, action (1=start, 2=end, 3=stun), titan name (u64).
    // Sent twice over UDP; deduplicated per (slot, sequence). Host relays client jack events to all other clients.
    constexpr uint32_t JACK_MAGIC = 0x434D4A31;   // "CMJ1"
    constexpr size_t JACK_PACKET = 24;
    enum JackAction : uint32_t { JACK_START = 1, JACK_END = 2, JACK_STUN = 3 };
    constexpr uint32_t JACKING_VTABLE = 0x820123B4;
    constexpr uint32_t BEHAVIOURS_CACHE_OWNER = 0x82482650, BEHAVIOURS_CACHE_COUNT = 0x8248264C, BEHAVIOURS_CACHE = 0x82482508;
    // magic, slot, sequence, the pad, camera forward (x, z), the player's position (x, y, z), flags
    constexpr size_t PAD_PACKET = 12 + 12 + 8 + 12 + 4;
    // V2 backwards-compatible tail (+32 B): u32 sendMs, u8 logCount, u8 vflags (bit 0 = airborne),
    // u16 logHead, and 4 newest button transitions {u16 msAgo, u16 wButtons, u8 lt, u8 rt}.
    constexpr size_t PAD_PACKET_V2 = PAD_PACKET + 32;
    constexpr uint32_t GAME_DATABASE = 0x824A76A4;  // CGameDatabase: players at +16 / +20
    constexpr uint32_t CRASH_TABLE = 0x8249D778;    // Crash* [2], by player index
    constexpr size_t RECORD = 64;
    constexpr size_t HEADER = 16;           // magic, sequence, record count, host frame
    constexpr size_t MAX_PACKET = 1152;     // under both usual internet MTU and EOS_P2P_MAX_PACKET_SIZE (1170)
    constexpr uint32_t CACTOR_VTABLE = 0x820007A4;
    // CDamageableBehaviour: its actor at +28, -> hitpoints at +64 (dev/dev_cheats.cpp)
    // DAMAGEABLE_STRENGTH: the strength a hit needs to deal damage, set by a breakable's stage (BreakableBase,
    // sub_8214FF10): 0 for a big mojo plant's first two, 15 (a titan's) for its last.
    constexpr uint32_t BEHAVIOUR_ACTOR = 28, DAMAGEABLE_HITPOINTS = 64, DAMAGEABLE_STRENGTH = 136;
    constexpr uint32_t DAMAGEABLE_VTABLE = 0x8201145C;  // CDamageableBehaviour
    constexpr uint32_t PHYSICS_VTABLE = 0x8201563C;     // CPhysicsBehaviour
    // Client: a character further than this from the host's record goes there through its physics, at most
    // every CHARACTER_SNAP_MS (CRASH_MP_CHARACTER_SNAP, units).
    constexpr float CHARACTER_SNAP = 0.75f;
    constexpr uint64_t CHARACTER_SNAP_MS = 200;

    // Heap pointers the game hands out: virtual (0x40000000..) or physical (0xA0000000..) memory.
    bool GuestPointer(uint32_t p) { return (p >= 0x40000000 && p < 0x7F000000) || (p >= 0xA0000000 && p < 0xC0000000); }

    enum class Role { None, Host, Client };

    // Players by slot (the host 0, clients 1-7) and by local index (the game's player index on this
    // machine): each machine plays its own slot as player 1 (camera, HUD, controller 0); the other
    // slots follow in order on players 2-8. Every machine spawns the players in the same order with
    // the same names, so a host record of player index g is slot g.
    uint32_t LocalIndex(uint32_t mine, uint32_t slot) { return slot == mine ? 0 : slot < mine ? slot + 1 : slot; }
    uint32_t SlotOf(uint32_t mine, uint32_t index) { return index == 0 ? mine : index - 1 < mine ? index - 1 : index; }

    uint32_t PlayerActor(uint32_t index)
    {
        uint32_t crash = mp::PlayerCrash(index);
        uint32_t physics = crash ? LoadBE32(crash + 0xDC) : 0;
        uint32_t actor = GuestPointer(physics) ? LoadBE32(physics + 96) : 0;
        return GuestPointer(actor) ? actor : 0;
    }

    struct Record
    {
        uint64_t name = 0;
        float m[12]{};     // rows 0-3, xyz
        float hitpoints = -1;
        uint32_t flags = 0;
        uint32_t frame = 0;  // the extra-fodder stream has a different recipient set, so it orders by host frame
        uint64_t at = 0;   // client: when it came (an actor the host no longer has is forgotten, RECORD_KEEP_MS)
    };

    constexpr uint64_t RECORD_KEEP_MS = 3000;  // the host sends every actor at least once a second
    constexpr uint32_t RECORD_COOP_FODDER = 4;

    uint32_t ControllerType(uint32_t actor)
    {
        uint32_t controller = GuestPointer(actor) ? LoadBE32(actor + 0x1C) : 0;
        return GuestPointer(controller) ? LoadBE32(controller) : 0;
    }

    bool IsEnemy(uint32_t actor)
    {
        switch (ControllerType(actor))
        {
        case 0x82017B04:  // NPCBase
        case 0x82017B8C:  // NPCBaseJackable
        case 0x82017D5C:  // Fodder
        case 0x82017E5C:  // Strong
        case 0x82017F0C:  // Bear
        case 0x82017CDC:  // Captain
        case 0x82017C5C:  // Boss
            return true;
        }
        return false;
    }

    // The characters the AI moves: the behaviour controller (actor +0x1C) of an NPCBase (Fodder, the
    // jackable titans, Boss...; private/symbols/rtti.json). Only theirs are mirrored by transform: every
    // other actor runs the same on every machine, and the props a player stands on are physics bodies
    // (Platform: the mushroom pads, teeters, whumpa bridges) that the host's transform held still under a
    // player the host's world had elsewhere: a pad far from the host never bounced. Not the Projectile
    // class (thrown weapons: each machine's own, reused round-robin by the launchers). With the enemies their
    // Accessory actors (a Chiratta's hat and goggles), which stayed where they were spawned on a client.
    // CRASH_MP_MIRROR=all (tests): every actor, as before.
    bool IsCharacter(uint32_t actor)
    {
        static const bool all = [] {
            const char* e = getenv("CRASH_MP_MIRROR");
            return e && !strcmp(e, "all");
        }();
        return all || IsEnemy(actor) || ControllerType(actor) == 0x8201662C;  // Accessory
    }

    struct Net
    {
        Role role = Role::None;
        socket_t sock = INVALID_SOCKET;
        int localPort = 0;
        // The I/O thread (IoLoop) owns the receiving; game packets wait here for the game thread.
        struct Packet
        {
            sockaddr_in from;
            std::vector<uint8_t> data;
            uint64_t at = 0;  // IoLoop arrival timestamp (NowMs)
        };
        std::mutex queueMutex;
        std::deque<Packet> queue;
        std::thread io;
        std::atomic<bool> ioRun{ false };
        bool wasInLevel = false;
        sockaddr_in peer{};       // client: the host
        sockaddr_in clients[mp::MAX_PLAYERS]{};  // host: each client's address (slot 1-7), learnt from its pads
        bool lobbyClient[mp::MAX_PLAYERS]{};     // host: that address came from the lobby: pads from elsewhere are dropped
        uint32_t slot = 0, players = 2;
        std::atomic<bool> coopScaling{false};
        std::unordered_set<uint64_t> coopSpawnNames;  // hashes of the extra CActionSpawnEnemy names, per level
        std::unordered_set<uint64_t> coopActors;
        std::unordered_set<uint64_t> coopReady[mp::MAX_PLAYERS];
        std::unordered_map<uint64_t, Record> coopDeaths;
        uint64_t lastCoopReady = 0;
        uint64_t coopMissing = 0;
        int hz = 30;
        bool suppressAi = false, suppressObjectives = false;
        uint32_t sequence = 0;
        uint64_t lastSend = 0, lastFull = 0, lastStats = 0;
        // host: what was last sent per actor; stats
        std::unordered_map<uint64_t, Record> sent;
        uint64_t bytes = 0, packets = 0, records = 0, snapshots = 0, frames = 0;
        size_t lastActorCount = 0;
        // client: newest record per actor, local actor per name
        std::unordered_map<uint64_t, Record> latest;
        std::unordered_map<uint64_t, uint32_t> local;
        uint64_t applied = 0, missing = 0, received = 0;
        float maxDrift = 0;  // client: the largest distance between a character and the host's record before the write
        uint32_t lastSequence = 0, lost = 0;
        uint64_t lastSyncTrace = 0, lastPacketAt = 0, teleports = 0, lastPrune = 0;
        // M2: the client's pad on the host / sent by the client
        std::mutex padMutex;  // the pads and the clients' addresses (the input thread reads them)
        XINPUT_GAMEPAD remotePad[mp::MAX_PLAYERS]{};  // by slot
        float remoteForward[mp::MAX_PLAYERS][2]{};    // by slot: the sender's camera forward (x, z) its stick was read with
        // by slot: where the sender's player was when it sent its pad (its machine moves it: the others
        // correct their copy to it, CorrectRemotePlayers), and whether it was in play
        float remotePos[mp::MAX_PLAYERS][3]{};
        float remoteVel[mp::MAX_PLAYERS][3]{};        // by slot: smoothed velocity from consecutive remotePos packets
        bool remoteIdleSteer[mp::MAX_PLAYERS]{};      // by slot: hysteresis latch for idle Steer catch-up
        bool remoteInPlay[mp::MAX_PLAYERS]{};
        bool remoteRiding[mp::MAX_PLAYERS]{};
        bool remoteAirborne[mp::MAX_PLAYERS]{};
        uint64_t remoteGroundedSince[mp::MAX_PLAYERS]{};
        uint32_t remoteSendMs[mp::MAX_PLAYERS]{};
        bool haveRemoteSendMs[mp::MAX_PLAYERS]{};
        // Edge-preserving per-slot button queue so quick jump taps and double-jump release edges
        // are never swallowed when multiple pad packets arrive in a single receiver tick.
        struct BtnEvent
        {
            uint16_t buttons = 0;
            uint8_t lt = 0, rt = 0;
            uint32_t senderMs = 0;
        };
        std::deque<BtnEvent> remoteBtnQueue[mp::MAX_PLAYERS];
        uint16_t remoteBtnSerial[mp::MAX_PLAYERS]{};
        bool haveBtnSerial[mp::MAX_PLAYERS]{};
        BtnEvent remoteBtnShown[mp::MAX_PLAYERS]{};
        uint64_t remoteBtnShownAt[mp::MAX_PLAYERS]{};
        uint64_t remoteBtnConsumedEpoch[mp::MAX_PLAYERS]{};
        uint64_t pollEpoch = 0;
        uint64_t remoteNotRidingSince[mp::MAX_PLAYERS]{};
        uint64_t remotePosAt[mp::MAX_PLAYERS]{};
        // the game thread's view of player 1 for the input reads (LocalPad, Leash): where it is, in play,
        // and the way away from the others when it is past the leash (0, 0 within it)
        float myPos[3]{}, awayX = 0, awayZ = 0;
        bool myInPlay = false;
        bool myRiding = false;
        // Game thread: until when the players are not where they play (a cutscene and the game's placing after it:
        // CUTSCENE_QUIET_MS). Their places then are parking spots: sent as such they pulled the copies elsewhere
        // 160 units away for a moment (a player "born" far ahead).
        uint64_t quietUntil = 0;
        uint64_t remotePadAt[mp::MAX_PLAYERS]{}, padSequence[mp::MAX_PLAYERS]{}, padPackets = 0;
        XINPUT_GAMEPAD lastSentPad{};
        float lastSentForward[2]{};
        float lastSentPos[3]{};
        uint64_t lastPadSend = 0, sentPadSequence = 0;
        // Sender-side ring of the 8 newest button/trigger transitions (newest 4 carried in every V2 packet).
        struct SentBtnChange
        {
            uint16_t serial = 0;
            uint32_t ms = 0;
            uint16_t buttons = 0;
            uint8_t lt = 0, rt = 0;
        };
        SentBtnChange sentBtnRing[8]{};
        uint32_t sentBtnCount = 0;
        uint16_t sentBtnSerial = 0;
        int padBurstLeft = 0;
        uint64_t lastCorrectAt = 0;
        uint64_t nudges = 0;
        float snap = 1.0f;  // a remote player's position error corrected through the physics
        uint32_t lookDone[mp::MAX_PLAYERS] = {};  // the players' drawables whose colour was set (by local index)
        uint64_t lastSnap[mp::MAX_PLAYERS] = {};  // client: last correction of each player (by local index)
        float lastRecordPos[mp::MAX_PLAYERS][3] = {}, lastLocalPos[mp::MAX_PLAYERS][3] = {};  // client: to tell a standing player
        uint64_t recordMovedAt[mp::MAX_PLAYERS] = {}, localMovedAt[mp::MAX_PLAYERS] = {};
        // Each actor's damageable behaviour, learnt from AdjustHitpoints (it sets every character's
        // hitpoints when it comes up); client: the host's hitpoints being applied, damage dropped
        std::unordered_map<uint32_t, uint32_t> damageables;
        std::unordered_map<uint32_t, uint32_t> physics;          // client: each character's physics behaviour (FindPhysics)
        std::unordered_map<uint32_t, uint32_t> jackings;         // actor -> CJackingBehaviour (vtable 0x820123B4)
        // StartJacking (sub_82120C08) overwrites titanActor + 8 with a generic "JackedCharacterN" hash.
        // Keep the original pre-jack network ID per actor while the renamed hash matches so NameOf() stays stable.
        struct RenamedActor { uint64_t origName = 0, renamedName = 0; };
        std::unordered_map<uint32_t, RenamedActor> origNames;
        // Pending and deduplicated CMJ1 jack/stun events.
        struct JackEvent
        {
            uint32_t slot = 0;
            uint32_t action = 0;
            uint64_t titanName = 0;
            uint64_t queuedAt = 0;
            uint64_t lastTryAt = 0;
            int tries = 0;
        };
        std::vector<JackEvent> jackEvents;
        std::deque<uint32_t> jacksDone[mp::MAX_PLAYERS];
        uint32_t jackSequence = 0;
        bool applyingJack = false;
        std::unordered_map<uint64_t, uint64_t> lastStunSent;
        uint32_t titanInterests[mp::MAX_PLAYERS]{};  // remote riding titan's camera interest removed in LocalCamera
        std::unordered_map<uint64_t, uint64_t> characterSnapAt;  // client: a character's last move through its physics
        float characterSnap = CHARACTER_SNAP;
        uint64_t characterSnaps = 0;
        bool applyingHitpoints = false;
        float recordHitpoints[mp::MAX_PLAYERS] = {-1, -1, -1, -1, -1, -1, -1, -1};
        uint32_t interests[mp::MAX_PLAYERS]{};  // the players' camera interests (LocalCamera)
        float lastSnapPos[mp::MAX_PLAYERS][3]{};  // client: the last correction's target, and how many went there in a row
        uint32_t snapRepeats[mp::MAX_PLAYERS]{};  // trace: the host's last hitpoints (fraction) for each player
        uint64_t hitpointsApplied = 0, damageDropped = 0;
        // Host: actors whose hitpoints reached 0 (name -> until when): their records say 0 for BROKEN_HOLD_MS. A
        // mojo plant's go 1 -> 0 -> 1 (broken, then the stump's) within a frame, so a snapshot never saw the 0
        // and the plants a client hit broke on the host only.
        std::unordered_map<uint64_t, uint64_t> brokenUntil;
        // Client: when the host's 0 was applied to an actor (name): once per hold, the stump (hitpoints back at
        // 1 at once) is not broken again.
        std::unordered_map<uint64_t, uint64_t> brokenAt;
        std::unordered_map<uint64_t, uint64_t> zeroSince;  // when the records' 0 for an actor began
        // Client: its own player's hits (Hitpoints): the actor's hitpoints are this machine's until then (the
        // host's records are a round trip behind), and the HIT packets' sequence.
        std::unordered_map<uint64_t, uint64_t> predictedUntil;
        uint32_t hitSequence = 0;
        // Host: the clients' hits to apply (game thread), the sequences applied per slot, and the one being
        // applied (its damage counts although a remote player's copy deals it).
        struct Hit
        {
            uint32_t slot = 0;
            uint64_t name = 0;
            float delta = 0, strength = 0;
        };
        std::vector<Hit> hits;
        std::deque<uint32_t> hitsDone[mp::MAX_PLAYERS];
        bool applyingHit = false;
        uint32_t hitSlot = ~0u;  // the slot whose hit is being applied
        // Host: the STAGE packets' sequence. Client: the stages to land (names) and the sequences landed.
        uint32_t stageSequence = 0;
        struct Stage
        {
            uint64_t name = 0;
            float strength = 0;
        };
        std::vector<Stage> stages;
        std::deque<uint32_t> stagesDone;
        uint64_t hitsApplied = 0, copyHitsDropped = 0;
    };

    struct CoopScaling
    {
        double health, stun, enemyDamage;
    };

    const CoopScaling* ScalingFor(const Net& n)
    {
        static constexpr CoopScaling scaling[] = {
            {1.35, 1.25, 1.10}, {1.80, 1.50, 1.25}, {2.30, 1.80, 1.40}
        };
        uint32_t players = n.players;
        return n.role != Role::None && players >= 2 && players <= 4 &&
                       n.coopScaling.load(std::memory_order_relaxed)
                   ? &scaling[players - 2] : nullptr;
    }

    uint32_t Get32(const uint8_t* p);

    bool SameAddress(const sockaddr_in& a, const sockaddr_in& b)
    {
        return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
    }

    // Lobby packets on the I/O thread, STUN answers to mp_nat, the rest queued for the game thread (at
    // most 4096: a game thread that stopped reading, in the menus, keeps only the newest). An address
    // sending more than 600 packets in a second (a game sends ~100) is not heard for the rest of it.
    void IoLoop(Net* n)
    {
        std::vector<uint8_t> buffer(2048);
        std::vector<uint8_t> relayPayload;
        std::unordered_map<uint64_t, uint32_t> counts;
        uint64_t second = 0;
        while (n->ioRun.load())
        {
            if (mp::NowMs() / 1000 != second)
                second = mp::NowMs() / 1000, counts.clear();
            fd_set set;
            FD_ZERO(&set);
            FD_SET(n->sock, &set);
            bool eosActive = mp::eos::GetState() != mp::eos::State::Off;
            timeval wait{ 0, eosActive ? 5000 : 50000 };
            if (select(int(n->sock) + 1, &set, nullptr, nullptr, &wait) > 0)
            {
                for (;;)
                {
                    sockaddr_in from{};
                    socklen_t fromSize = sizeof(from);
                    int got = int(recvfrom(n->sock, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromSize));
                    if (got <= 0)
                        break;
                    uint32_t fromIp = ntohl(from.sin_addr.s_addr);
                    int fromPort = ntohs(from.sin_port);
                    const uint8_t* pktData = buffer.data();
                    size_t pktSize = size_t(got);
                    uint32_t virtIp = 0;
                    int virtPort = 0;
                    mp::relay::InboundResult rr =
                        mp::relay::OnPacket(fromIp, fromPort, pktData, pktSize, virtIp, virtPort, relayPayload);
                    if (rr == mp::relay::InboundResult::Consumed)
                        continue;
                    if (rr == mp::relay::InboundResult::Rewritten)
                    {
                        fromIp = virtIp;
                        fromPort = virtPort;
                        from.sin_addr.s_addr = htonl(virtIp);
                        from.sin_port = htons(uint16_t(virtPort));
                        pktData = relayPayload.data();
                        pktSize = relayPayload.size();
                    }
                    uint64_t sender = uint64_t(from.sin_addr.s_addr) << 16 | from.sin_port;
                    if (++counts[sender] > 600 || counts.size() > 4096)
                        continue;
                    if (mp::nat::OnPacket(pktData, pktSize))
                        continue;
                    if (pktSize >= 4 && Get32(pktData) == mp::lobby::MAGIC)
                    {
                        mp::lobby::OnPacket(fromIp, fromPort, pktData, pktSize);
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(n->queueMutex);
                    if (n->queue.size() >= 4096)
                        n->queue.pop_front();
                    n->queue.push_back({ from, std::vector<uint8_t>(pktData, pktData + pktSize), mp::NowMs() });
                }
            }
            mp::relay::IoTick();
            mp::eos::IoTick();
            {
                uint32_t eosIp = 0;
                int eosPort = 0;
                std::vector<uint8_t> eosPayload;
                while (mp::eos::PopPacket(eosIp, eosPort, eosPayload))
                {
                    if (eosPayload.empty())
                        continue;
                    uint64_t sender = uint64_t(htonl(eosIp)) << 16 | htons(uint16_t(eosPort));
                    if (++counts[sender] > 600 || counts.size() > 4096)
                        continue;
                    if (eosPayload.size() >= 4 && Get32(eosPayload.data()) == mp::lobby::MAGIC)
                    {
                        mp::lobby::OnPacket(eosIp, eosPort, eosPayload.data(), eosPayload.size());
                        continue;
                    }
                    sockaddr_in from{};
                    from.sin_family = AF_INET;
                    from.sin_addr.s_addr = htonl(eosIp);
                    from.sin_port = htons(uint16_t(eosPort));
                    std::lock_guard<std::mutex> lock(n->queueMutex);
                    if (n->queue.size() >= 4096)
                        n->queue.pop_front();
                    n->queue.push_back({ from, std::move(eosPayload), mp::NowMs() });
                }
            }
            mp::lobby::IoTick();
        }
    }

    bool OpenSocket(Net& n, int port)
    {
#ifdef _WIN32
        static bool started = [] {
            WSADATA wsa;
            return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        }();
        (void)started;
#endif
        n.sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(uint16_t(port));
        if (n.sock == INVALID_SOCKET || bind(n.sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 || !SetNonBlocking(n.sock))
        {
            Log("[mp] net: no UDP socket on port %d", port);
            if (n.sock != INVALID_SOCKET)
                CloseSocket(n.sock);
            n.sock = INVALID_SOCKET;
            return false;
        }
        int on = 1;
        setsockopt(n.sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
        socklen_t size = sizeof(local);
        getsockname(n.sock, reinterpret_cast<sockaddr*>(&local), &size);
        n.localPort = ntohs(local.sin_port);
        n.ioRun = true;
        n.io = std::thread(IoLoop, &n);
        return true;
    }

    // A queued game packet (game thread).
    bool PopPacket(Net& n, uint8_t* buffer, size_t capacity, int& got, sockaddr_in& from, uint64_t* arrivedAt = nullptr)
    {
        std::lock_guard<std::mutex> lock(n.queueMutex);
        if (n.queue.empty())
            return false;
        Net::Packet& packet = n.queue.front();
        got = int(std::min(capacity, packet.data.size()));
        memcpy(buffer, packet.data.data(), size_t(got));
        from = packet.from;
        if (arrivedAt)
            *arrivedAt = packet.at ? packet.at : mp::NowMs();
        n.queue.pop_front();
        return true;
    }

    Net& N()
    {
        static Net& net = *[] {
            Net* made = new Net;
            Net& n = *made;
            const char* role = getenv("CRASH_MP_ROLE");
            if (!mp::Enabled() || !role)
                return made;
            n.role = !strcmp(role, "host") ? Role::Host : !strcmp(role, "client") ? Role::Client : Role::None;
            if (n.role == Role::None)
                return made;
            if (const char* hz = getenv("CRASH_MP_HZ"))
                n.hz = std::max(1, atoi(hz));
            n.players = mp::Players();
            const char* scaling = getenv("CRASH_MP_COOP_SCALING");
            n.coopScaling = !scaling || strcmp(scaling, "0") != 0;
            if (n.role == Role::Client)
            {
                const char* slot = getenv("CRASH_MP_SLOT");
                n.slot = uint32_t(std::clamp(slot ? atoi(slot) : 1, 1, int(n.players) - 1));
            }
            if (const char* snap = getenv("CRASH_MP_SNAP"))
                n.snap = float(atof(snap));
            if (const char* snap = getenv("CRASH_MP_CHARACTER_SNAP"))
                n.characterSnap = float(atof(snap));
            if (const char* s = getenv("CRASH_MP_SUPPRESS"))
            {
                n.suppressAi = strstr(s, "ai") != nullptr;
                n.suppressObjectives = strstr(s, "objectives") != nullptr;
            }
            int port = 47810;
            if (const char* p = getenv("CRASH_MP_PORT"))
                port = atoi(p);
            const char* peer = getenv("CRASH_MP_PEER");
            if (!OpenSocket(n, port + int(n.slot)))
            {
                n.role = Role::None;
                return made;
            }
            n.peer.sin_family = AF_INET;
            n.peer.sin_port = htons(uint16_t(port));
            inet_pton(AF_INET, peer && *peer ? peer : "127.0.0.1", &n.peer.sin_addr);
            // Until a client's first pad arrives the host sends to CRASH_MP_PEER (127.0.0.1) port + slot.
            for (uint32_t k = 1; k < n.players; ++k)
            {
                n.clients[k] = n.peer;
                n.clients[k].sin_port = htons(uint16_t(port + k));
            }
            Log("[mp] net: %s (player %u of %u) on UDP %d, peer %s, %d Hz, suppress ai %d objectives %d",
                n.role == Role::Host ? "host" : "client", n.slot + 1, n.players, n.localPort,
                peer && *peer ? peer : "127.0.0.1", n.hz, int(n.suppressAi), int(n.suppressObjectives));
            return made;
        }();
        return net;
    }

    float LoadF(uint32_t guest)
    {
        uint32_t bits = LoadBE32(guest);
        float f;
        memcpy(&f, &bits, 4);
        return f;
    }

    // The view camera's forward on the ground (x, z): CRenderManager (manager 12) +356 = the
    // pure3d::VectorCamera, its direction at +228. The game walks a player along stick.x * right +
    // stick.y * forward with right = (forward.z, -forward.x) (input::StickToWorld sub_821EBC70,
    // sub_82253818): a remote player's stick only means the same direction under the same camera.
    bool CameraForward(float& x, float& z)
    {
        uint32_t render = LoadBE32(0x824A7A24 + 28 + 4 * 12);
        uint32_t camera = GuestPointer(render) || (render >= 0x82000000 && render < 0x83000000) ? LoadBE32(render + 356) : 0;
        if (!GuestPointer(camera) && !(camera >= 0x82000000 && camera < 0x83000000))
            return false;
        x = LoadF(camera + 228);
        z = LoadF(camera + 236);
        float length = std::sqrt(x * x + z * z);
        if (!(length > 1e-3f) || !std::isfinite(length))
            return false;
        x /= length;
        z /= length;
        return true;
    }

    void StoreF(uint32_t guest, float f)
    {
        uint32_t bits;
        memcpy(&bits, &f, 4);
        StoreBE32(guest, bits);
    }

    uint64_t RawNameOf(uint32_t actor) { return (uint64_t(LoadBE32(actor + 8)) << 32) | LoadBE32(actor + 12); }

    uint64_t NameOf(uint32_t actor)
    {
        uint64_t raw = RawNameOf(actor);
        auto& map = N().origNames;
        if (auto it = map.find(actor); it != map.end() && it->second.renamedName == raw)
            return it->second.origName;
        return raw;
    }

    uint32_t FindJackingBehaviour(Net& n, uint32_t actor)
    {
        if (!GuestPointer(actor))
            return 0;
        if (auto it = n.jackings.find(actor); it != n.jackings.end())
        {
            uint32_t b = it->second;
            if (GuestPointer(b) && LoadBE32(b) == JACKING_VTABLE && LoadBE32(b + BEHAVIOUR_ACTOR) == actor)
                return b;
            n.jackings.erase(it);
        }
        auto test = [&](uint32_t b) { return GuestPointer(b) && LoadBE32(b) == JACKING_VTABLE && LoadBE32(b + BEHAVIOUR_ACTOR) == actor; };
        bool cached = LoadBE32(BEHAVIOURS_CACHE_OWNER) == actor;
        uint32_t count = cached ? LoadBE32(BEHAVIOURS_CACHE_COUNT) : *g_memory.Translate(actor + 48);
        uint32_t list = cached ? BEHAVIOURS_CACHE : LoadBE32(actor + 32);
        for (uint32_t i = 0; i < std::min<uint32_t>(count, 64u) && (cached || GuestPointer(list)); ++i)
            if (uint32_t b = LoadBE32(list + 4 * i); test(b))
                return n.jackings[actor] = b;
        uint32_t controller = LoadBE32(actor + 0x1C);
        for (uint32_t o = 0; GuestPointer(controller) && o < 0x400; o += 4)
            if (uint32_t b = LoadBE32(controller + o); test(b))
                return n.jackings[actor] = b;
        return 0;
    }

    // The titan actor currently ridden by Crash `crashActor`, or 0 if on foot.
    uint32_t JackedTitanOfActor(Net& n, uint32_t crashActor)
    {
        if (!GuestPointer(crashActor))
            return 0;
        if (uint32_t jb = FindJackingBehaviour(n, crashActor))
        {
            uint32_t ptr = LoadBE32(jb + 36);
            uint32_t titan = GuestPointer(ptr) ? LoadBE32(ptr) : 0;
            if (GuestPointer(titan) && titan != crashActor)
                return titan;
        }
        for (uint32_t k = 0; k < 2; ++k)
        {
            uint32_t cur = LoadBE32(GAME_DATABASE + 16 + 4 * k), other = LoadBE32(GAME_DATABASE + 24 + 4 * k);
            if (!GuestPointer(cur) || !GuestPointer(other) || cur == other)
                continue;
            if (cur == crashActor)
                return other;
            if (other == crashActor)
                return cur;
        }
        return 0;
    }

    uint32_t JackedTitanOfPlayer(Net& n, uint32_t index) { return JackedTitanOfActor(n, PlayerActor(index)); }

    bool IsRiddenTitan(Net& n, uint32_t actor)
    {
        for (uint32_t i = 0; i < n.players; ++i)
            if (JackedTitanOfPlayer(n, i) == actor)
                return true;
        return false;
    }

    // The actor currently controlled by player `index`: its jacked titan if riding, else its Crash.
    uint32_t ActivePlayerActor(Net& n, uint32_t index)
    {
        uint32_t titan = JackedTitanOfPlayer(n, index);
        return titan ? titan : PlayerActor(index);
    }

    // Every actor the stream manager holds: the global room and each room.
    std::vector<uint32_t> Actors()
    {
        std::vector<uint32_t> out;
        uint32_t sm = mp::StreamManager();
        // Only with the level up: a current room and player 1 (the lists fill while loading).
        if (!sm || !LoadBE32(sm + 636) || mp::PlayerActors().empty())
            return out;
        std::vector<uint32_t> rooms{sm + 36};
        for (uint32_t p = LoadBE32(sm + 20); p && p < LoadBE32(sm + 24); p += 4)
            rooms.push_back(LoadBE32(p));
        for (uint32_t room : rooms)
            for (uint32_t p = LoadBE32(room + 344); p && p < LoadBE32(room + 348); p += 4)
                if (uint32_t actor = LoadBE32(p); actor && LoadBE32(actor) == CACTOR_VTABLE)
                    out.push_back(actor);
        return out;
    }

    // The actor's damageable behaviour, if AdjustHitpoints has seen it (and it is still that actor's).
    uint32_t Damageable(Net& n, uint32_t actor)
    {
        auto it = n.damageables.find(actor);
        if (it == n.damageables.end())
            return 0;
        uint32_t d = it->second;
        if (LoadBE32(d + BEHAVIOUR_ACTOR) != actor || !GuestPointer(LoadBE32(d + DAMAGEABLE_HITPOINTS)))
        {
            n.damageables.erase(it);
            return 0;
        }
        return d;
    }

    // An actor's damageable before it has taken a hit here (a player's, or a plant only the host's hits broke):
    // one of the pointers of the actor's behaviour controller (actor +0x1C, what Lua calls
    // m_BehaviourController.m_DamageableBehaviour), known by its vtable and its actor (+28).
    uint32_t FindDamageable(Net& n, uint32_t actor)
    {
        if (uint32_t d = Damageable(n, actor))
            return d;
        uint32_t controller = GuestPointer(actor) ? LoadBE32(actor + 0x1C) : 0;
        if (!GuestPointer(controller))
            return 0;
        for (uint32_t o = 0; o < 0x400; o += 4)
            if (uint32_t d = LoadBE32(controller + o); GuestPointer(d) && LoadBE32(d) == DAMAGEABLE_VTABLE &&
                                                      LoadBE32(d + BEHAVIOUR_ACTOR) == actor &&
                                                      GuestPointer(LoadBE32(d + DAMAGEABLE_HITPOINTS)))
            {
                n.damageables[actor] = d;
                return d;
            }
        return 0;
    }

    constexpr uint64_t BROKEN_HOLD_MS = 1500, ZERO_WAIT_MS = 400;
    constexpr uint64_t PREDICTED_MS = 700;  // a client's own hit: its hitpoints win over the host's records this long

    // A hit that came from another machine, the way the game's hit handler ends one (ApplyEnemyHit,
    // sub_82113470): the hitpoints, then at 0 the damage result (kind 4) to the actor. A breakable takes it as
    // its next stage (BreakableBase, sub_8214FF10: the stump of a small mojo plant; a big one only drops mojo,
    // its hitpoints back at 1); the hitpoints alone left at 0 broke a big plant whole, like a titan's hit.
    void LandHit(PPCContext& ctx, uint8_t* base, uint32_t damageable, double delta, uint32_t damager)
    {
        PPCContext call = ctx;
        call.r3.u64 = damageable;
        call.r5.u64 = damager;
        call.f1.f64 = delta;
        sub_82110448(call, base);
        uint32_t actor = LoadBE32(damageable + BEHAVIOUR_ACTOR);
        static uint32_t message = GuestAlloc(128);
        if (!message || !GuestPointer(actor) || LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)) > 0)
            return;
        call = ctx;
        call.r3.u64 = message;
        call.r4.u64 = 4;
        call.r5.u64 = actor;
        call.r6.u64 = 0;
        sub_82093BE0(call, base);
        call = ctx;
        call.r3.u64 = actor;
        call.r4.u64 = message;
        sub_82090268(call, base);
        call = ctx;
        call.r3.u64 = message;
        sub_82093C48(call, base);
    }

    // Moves an actor through its physics only: a CActionTeleport (message type 40) to the physics behaviour's
    // own handler (sub_82145358: the body, the transform, the stream manager). Writing the transform is not
    // enough: the physics keeps its own position and puts it back every frame.
    bool TeleportPhysics(PPCContext& ctx, uint8_t* base, uint32_t physics, float x, float y, float z)
    {
        uint32_t actor = GuestPointer(physics) ? LoadBE32(physics + 96) : 0;
        if (!GuestPointer(actor))
            return false;
        static uint32_t message = GuestAlloc(128), vector = GuestAlloc(16);
        if (!message || !vector)
            return false;
        StoreF(vector, x);
        StoreF(vector + 4, y);
        StoreF(vector + 8, z);
        StoreF(vector + 12, 1.0f);
        PPCContext call = ctx;
        call.r3.u64 = message;
        call.r4.u64 = vector;
        call.r5.u64 = 0;
        sub_820972D0(call, base);
        call = ctx;
        call.r3.u64 = physics;
        call.r4.u64 = actor;
        call.r5.u64 = message;
        sub_82145358(call, base);
        call = ctx;
        call.r3.u64 = message;
        sub_82097348(call, base);
        return true;
    }

    // A character's physics behaviour (CPhysicsBehaviour, vtable 0x8201563C, its actor at +96): one of the
    // pointers of the actor's behaviour controller (Lua m_BehaviourController.m_PhysicsBehaviour).
    uint32_t FindPhysics(Net& n, uint32_t actor)
    {
        auto it = n.physics.find(actor);
        if (it != n.physics.end() && LoadBE32(it->second) == PHYSICS_VTABLE && LoadBE32(it->second + 96) == actor)
            return it->second;
        uint32_t controller = GuestPointer(actor) ? LoadBE32(actor + 0x1C) : 0;
        if (!GuestPointer(controller))
            return 0;
        for (uint32_t o = 0; o < 0x400; o += 4)
            if (uint32_t p = LoadBE32(controller + o); GuestPointer(p) && LoadBE32(p) == PHYSICS_VTABLE && LoadBE32(p + 96) == actor)
            {
                n.physics[actor] = p;
                return p;
            }
        return 0;
    }

    uint32_t ActivePlayerPhysics(Net& n, uint32_t index)
    {
        if (uint32_t titan = JackedTitanOfPlayer(n, index))
            return FindPhysics(n, titan);
        uint32_t crash = mp::PlayerCrash(index);
        uint32_t phys = GuestPointer(crash) ? LoadBE32(crash + 0xDC) : 0;
        return GuestPointer(phys) && LoadBE32(phys) == PHYSICS_VTABLE ? phys : 0;
    }

    // Mirrors CPhysicsBehaviour::IsOnGround (sub_82144C98) directly in guest memory, plus vertical velocity (+116).
    bool PhysicsAirborne(uint32_t physics, float* outVy = nullptr)
    {
        if (!GuestPointer(physics) || LoadBE32(physics) != PHYSICS_VTABLE)
        {
            if (outVy)
                *outVy = 0.0f;
            return false;
        }
        float vy = LoadF(physics + 116);
        if (outVy)
            *outVy = vy;
        uint32_t bodySlot = LoadBE32(physics + 32);
        uint32_t body = GuestPointer(bodySlot) ? LoadBE32(bodySlot) : 0;
        if (GuestPointer(body) && ((*g_memory.Translate(body + 272) & 0x20) == 0))
            return false;
        uint32_t ctrlSlot = LoadBE32(physics + 64);
        if (GuestPointer(ctrlSlot) && LoadBE32(ctrlSlot) != 0)
            return false;
        return true;
    }

    // Collision-swept horizontal soft nudge via CPhysicsBehaviour type-25 subtype-3 handler (sub_82145238).
    // Sweeps the ellipsoid (+84) without clearing the active controller (+64) or velocity (+112..120),
    // so there is zero falling animation and zero jump-momentum loss; preserves airborne timer (+224) and +245.
    bool SoftNudgePhysics(PPCContext& ctx, uint8_t* base, uint32_t physics, float dx, float dz)
    {
        if (!GuestPointer(physics) || LoadBE32(physics) != PHYSICS_VTABLE)
            return false;
        uint32_t actor = LoadBE32(physics + 96);
        uint32_t ellipsoid = LoadBE32(physics + 84);
        uint32_t stamp = LoadBE32(physics + 28);
        if (!GuestPointer(actor) || !GuestPointer(LoadBE32(actor + 44)) || !GuestPointer(ellipsoid) || !GuestPointer(stamp))
            return false;
        static uint32_t msg = GuestAlloc(128);
        if (!msg)
            return false;
        StoreF(msg + 68, dx);
        StoreF(msg + 72, 0.0f);
        StoreF(msg + 76, dz);
        *g_memory.Translate(msg + 93) = 0;
        uint32_t saved224 = LoadBE32(physics + 224);
        uint8_t saved245 = *g_memory.Translate(physics + 245);
        PPCContext call = ctx;
        call.r3.u64 = physics;
        call.r4.u64 = actor;
        call.r5.u64 = msg;
        sub_82145238(call, base);
        StoreBE32(physics + 224, saved224);
        *g_memory.Translate(physics + 245) = saved245;
        return true;
    }

    // The host's hitpoints for an actor it mirrors: its hits (and the deaths they bring) land here too.
    void ApplyHitpoints(PPCContext& ctx, uint8_t* base, Net& n, uint32_t actor, const Record& r, uint64_t name, bool player = false)
    {
        if (!player)
            if (auto it = n.predictedUntil.find(name); it != n.predictedUntil.end() && mp::NowMs() < it->second)
                return;  // this player's own hit: the host's record of it is on its way
        uint32_t damageable = r.hitpoints < 0 ? 0 : FindDamageable(n, actor);
        if (!damageable)
            return;
        float local = LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)), wanted = r.hitpoints;
        if (player)
        {
            uint32_t max = LoadBE32(damageable + 68);
            if (!GuestPointer(max) || LoadF(max) <= 0)
                return;
            wanted = std::min(r.hitpoints, 1.0f) * LoadF(max);
        }
        if (local < 0 || std::abs(local - wanted) <= 0.01f)
            return;
        if (!player && wanted <= 0)
        {
            // The host's STAGE packet lands it first; the records' 0 only when that packet was lost (seen
            // for ZERO_WAIT_MS with no stage landed).
            uint64_t now = mp::NowMs(), &since = n.zeroSince[name];
            if (!since || now - since > BROKEN_HOLD_MS)
                since = now;
            uint64_t& at = n.brokenAt[name];
            if ((at && now - at < 2500) || now - since < ZERO_WAIT_MS)
                return;
            at = now;
        }
        n.applyingHitpoints = true;
        if (player)
        {
            PPCContext call = ctx;
            call.r3.u64 = damageable;
            call.r5.u64 = 0;
            call.f1.f64 = double(wanted) - local;
            sub_82110448(call, base);
        }
        else
            LandHit(ctx, base, damageable, double(wanted) - local, 0);
        n.applyingHitpoints = false;
        n.hitpointsApplied++;
        if (mp::Trace())
            Log("[mp] client: %08X hitpoints %.1f -> %.1f (host)", uint32_t(name), local, wanted);
    }

    // A player's own physics keeps its position and puts the transform back every frame: a player is
    // moved through the physics. CPhysicsBehaviour::Teleport (sub_82142338, what the scripts use) sends
    // a CActionTeleport (message type 40) to the whole actor, and the Crash takes the other player
    // along; here the message goes to the physics' own handler only (sub_82145358: the body, the
    // transform, the stream manager), so only this player moves. The physics behaviour is the player's
    // Crash (0x8249D778[index]) +0xDC; its +96 is the actor.
    bool TeleportPlayer(PPCContext& ctx, uint8_t* base, uint32_t actor, float x, float y, float z)
    {
        std::vector<uint32_t> crashes = mp::ExtraCrashes();
        crashes.push_back(LoadBE32(CRASH_TABLE));
        crashes.push_back(LoadBE32(CRASH_TABLE + 4));
        for (uint32_t crash : crashes)
            if (uint32_t physics = GuestPointer(crash) ? LoadBE32(crash + 0xDC) : 0; GuestPointer(physics) && LoadBE32(physics + 96) == actor)
                return mp::TeleportCrash(ctx, base, crash, x, y, z);
        return false;
    }

    // Trace: both players' positions.
    void TracePlayers(const char* role, uint64_t now)
    {
        char line[900];
        int k = snprintf(line, sizeof(line), "[mp] anim %s t=%llu", role, (unsigned long long)now);
        {
            uint32_t render = LoadBE32(0x824A7A24 + 28 + 4 * 12);
            uint32_t camera = render ? LoadBE32(render + 356) : 0;
            if (camera)
                k += snprintf(line + k, sizeof(line) - k, " cam (%.1f, %.1f, %.1f)", LoadF(camera + 216), LoadF(camera + 220),
                              LoadF(camera + 224));
        }
        for (uint32_t i = 0; i < mp::MAX_PLAYERS && k < int(sizeof(line)) - 100; ++i)
        {
            uint32_t actor = PlayerActor(i);
            uint32_t xf = actor ? LoadBE32(actor + 44) : 0;
            if (!GuestPointer(xf))
                continue;
            uint32_t crash = mp::PlayerCrash(i);
            k += snprintf(line + k, sizeof(line) - k, " | P%u (%.1f, %.1f, %.1f) co-op %u hp %.0f (host %.2f)", i + 1, LoadF(xf + 48),
                          LoadF(xf + 52), LoadF(xf + 56), GuestPointer(crash) ? LoadBE32(crash + 300) : 9,
                          mp::PlayerHitpoints(i), N().recordHitpoints[i]);
        }
        Log("%s", line);
    }

    // The jacked palette pointers FixLooks replaced (by drawable: its field and the original value). The
    // drawable releases both of its palettes when it goes: with a replaced one the normal palette was
    // released twice and a level's unload crashed (_purecall in ~CCharacterObject, online, 3 players).
    // Put back by the ~CCharacterObject hook below (CActor::PrepareForDelete deletes the drawable
    // before ~Crash runs).
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>>& ReplacedPalettes()
    {
        static std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> replaced;
        return replaced;
    }

    // Each player keeps its colour on every machine. The game draws player 1 with the Crash template's
    // normal palette and player 2 with its jacked one ("Crash_Player2.bmp"): the character drawable
    // (CCharacterObject: Crash +0xE0 is the CCharacterRenderBehaviour, its +92 the drawable) copies the
    // normal palette of its variant (+4548; palettes at +4516 normal / +4532 jacked) into its base
    // (+348, sub_8222C2D8) at setup, and blends it every frame toward the jacked one by +0x15D0
    // (sub_822212C0; player 2's stays at the jacked end) into the palette it draws with (+0x11C8, 256
    // ARGB words). Here each player's colour is its slot's (mp_colors.h: the lobby's roster, or the
    // defaults), fixed (base and blend target the same): white = the jacked palette (pale), the others
    // the normal one, recoloured after every blend (mp_colors.cpp) unless orange. Done once per
    // drawable (a new level makes new ones) and again when the slot's colour changes (the host's
    // lobby at the HUB). Also for the local prototype with more than 2 players (CRASH_MP_PLAYERS).
    void FixLooks(PPCContext& ctx, uint8_t* base, Net& n, uint32_t players)
    {
        for (uint32_t i = 0; i < players; ++i)
        {
            uint32_t crash = mp::PlayerCrash(i);
            uint32_t render = crash ? LoadBE32(crash + 0xE0) : 0;
            uint32_t d = GuestPointer(render) && LoadBE32(render) == 0x82015BC4 ? LoadBE32(render + 92) : 0;
            uint32_t slot = SlotOf(n.slot, i), colour = mp::colors::ForSlot(slot);
            if (!GuestPointer(d) || !mp::PlayerOnFoot(i) || (d == n.lookDone[i] && mp::colors::PaintedWith(d) == int(colour)))
                continue;
            uint32_t variant = LoadBE32(d + 4548) & 3, field = d + 4532 + variant * 4;
            uint32_t normal = LoadBE32(d + 4516 + variant * 4), jacked = LoadBE32(field);
            auto& replaced = ReplacedPalettes();
            if (auto it = replaced.find(d); it != replaced.end())
                jacked = it->second.second;  // painted before: its own jacked palette
            if (!GuestPointer(normal) || !GuestPointer(jacked))
                continue;
            uint32_t look = mp::colors::UsesJacked(colour) ? jacked : normal;
            PPCContext call = ctx;
            call.r3.u64 = d + 348;
            call.r4.u64 = look + 16;
            sub_8222C2D8(call, base);
            if (look != jacked)
                replaced[d] = { field, jacked };
            else
                replaced.erase(d);
            StoreBE32(field, look);
            n.lookDone[i] = d;
            mp::colors::Paint(d, colour);
            Log("[mp] player %u (slot %u): %s", i + 1, slot + 1, mp::colors::Get(colour).id);
        }
    }

    // The players of a session (the lobby's roster) who are gone from it: their Crashes go out of the
    // level (RemovePlayer). Not for a session without a lobby (CRASH_MP_ROLE tests: no roster).
    void DepartedPlayers(PPCContext& ctx, uint8_t* base, Net& n)
    {
        mp::lobby::State state = mp::lobby::GetState();
        if (state != mp::lobby::State::Hosting && state != mp::lobby::State::Joined)
            return;
        std::vector<mp::lobby::Player> roster = mp::lobby::Players();
        if (roster.empty())
            return;
        for (uint32_t i = 1; i < n.players && i < mp::MAX_PLAYERS; ++i)
        {
            uint32_t slot = SlotOf(n.slot, i);
            if (std::none_of(roster.begin(), roster.end(), [slot](const mp::lobby::Player& p) { return p.slot == slot; }))
                mp::RemovePlayer(ctx, base, i);
        }
    }

    // Trace: the actors spawned after the level came up (the objectives' enemies), name, controller
    // (actor +0x1C) and position.
    void TraceEnemies(const char* role, uint64_t now)
    {
        static std::unordered_map<uint32_t, bool> initial;
        std::vector<uint32_t> actors = Actors();
        if (initial.empty())
        {
            for (uint32_t actor : actors)
                initial[actor] = true;
            return;
        }
        char line[512];
        int k = snprintf(line, sizeof(line), "[mp] enemies %s t=%llu", role, (unsigned long long)now);
        int count = 0;
        for (uint32_t actor : actors)
        {
            uint32_t xf = LoadBE32(actor + 44);
            if (initial.count(actor) || !GuestPointer(xf))
                continue;
            if (++count <= 6 && k < int(sizeof(line)) - 60)
            {
                uint32_t damageable = Damageable(N(), actor);
                k += snprintf(line + k, sizeof(line) - k, " | %08X vt %08X (%.1f, %.1f, %.1f) hp %.1f", LoadBE32(actor + 12),
                              LoadBE32(LoadBE32(actor + 0x1C)), LoadF(xf + 48), LoadF(xf + 52), LoadF(xf + 56),
                              damageable ? LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)) : -1.0f);
            }
        }
        if (count)
            Log("%s (%d)", line, count);
    }

    bool Read(PPCContext& ctx, uint8_t* base, uint32_t actor, Record& r)
    {
        uint32_t xform = LoadBE32(actor + 44);
        if (!GuestPointer(xform))
            return false;
        r.name = NameOf(actor);
        for (int row = 0; row < 4; ++row)
            for (int c = 0; c < 3; ++c)
                r.m[row * 3 + c] = LoadF(xform + row * 16 + c * 4);
        uint32_t damageable = Damageable(N(), actor);
        r.hitpoints = damageable ? LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)) : -1.0f;
        if (auto broken = N().brokenUntil.find(r.name); broken != N().brokenUntil.end() && mp::NowMs() < broken->second)
            r.hitpoints = 0.0f;
        r.flags = N().coopActors.count(r.name) ? RECORD_COOP_FODDER : 0;
        for (uint32_t player : mp::PlayerActors())
            if (player == actor)
                r.flags |= 1;
        for (uint32_t i = 0; i < mp::MAX_PLAYERS; ++i)
            if (mp::PlayerCrash(i) && PlayerActor(i) == actor)
            {
                if (!mp::PlayerOnFoot(i))
                    r.flags |= 2;
                // A player's hitpoints go as a fraction of its maximum (machines may have different ones).
                float max = mp::PlayerMaxHitpoints(i), hp = mp::PlayerHitpoints(i);
                r.hitpoints = max > 0 && hp >= 0 ? hp / max : -1.0f;
            }
        return true;
    }

    bool Changed(const Record& a, const Record& b)
    {
        for (int i = 0; i < 12; ++i)
            if (std::abs(a.m[i] - b.m[i]) > 1e-3f)
                return true;
        return a.hitpoints != b.hitpoints || a.flags != b.flags;
    }

    void Put32(std::vector<uint8_t>& out, uint32_t v)
    {
        for (int i = 3; i >= 0; --i)
            out.push_back(uint8_t(v >> (i * 8)));
    }

    void Put16(std::vector<uint8_t>& out, uint16_t v)
    {
        out.push_back(uint8_t(v >> 8));
        out.push_back(uint8_t(v));
    }

    uint32_t Get32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
    uint16_t Get16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
    bool SerialNewer(uint16_t a, uint16_t b) { return int16_t(a - b) > 0; }

    // The host sends to every client, a client to the host; `except` is a slot left out.
    void SendToPeers(Net& n, const uint8_t* data, size_t size, uint32_t except = ~0u)
    {
        if (n.role == Role::Client)
        {
            if (n.peer.sin_addr.s_addr)
                mp::net::SendTo(ntohl(n.peer.sin_addr.s_addr), ntohs(n.peer.sin_port), data, size);
            return;
        }
        sockaddr_in to[mp::MAX_PLAYERS];
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            memcpy(to, n.clients, sizeof(to));
        }
        for (uint32_t k = 1; k < n.players; ++k)
            if (k != except && to[k].sin_addr.s_addr)
                mp::net::SendTo(ntohl(to[k].sin_addr.s_addr), ntohs(to[k].sin_port), data, size);
    }

    void Flush(Net& n, std::vector<uint8_t>& packet, uint32_t count)
    {
        if (!count)
            return;
        // The sequence only for what is sent (a client counts the gaps as lost).
        uint32_t sequence = ++n.sequence;
        for (int i = 0; i < 4; ++i)
            packet[4 + i] = uint8_t(sequence >> (24 - 8 * i));
        packet[8] = uint8_t(count >> 24);
        packet[9] = uint8_t(count >> 16);
        packet[10] = uint8_t(count >> 8);
        packet[11] = uint8_t(count);
        SendToPeers(n, packet.data(), packet.size());
        n.bytes += (packet.size() + 28) * (n.role == Role::Host ? n.players - 1 : 1);  // + IPv4 and UDP headers
        n.packets++;
    }

    void PackRecord(std::vector<uint8_t>& packet, const Record& r)
    {
        Put32(packet, uint32_t(r.name >> 32));
        Put32(packet, uint32_t(r.name));
        for (float f : r.m)
        {
            uint32_t bits;
            memcpy(&bits, &f, 4);
            Put32(packet, bits);
        }
        uint32_t bits;
        memcpy(&bits, &r.hitpoints, 4);
        Put32(packet, bits);
        Put32(packet, r.flags);
    }

    void SendCoopRecords(Net& n, const std::vector<Record>& records)
    {
        if (records.empty())
            return;
        sockaddr_in clients[mp::MAX_PLAYERS];
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            memcpy(clients, n.clients, sizeof(clients));
        }
        for (uint32_t slot = 1; slot < n.players; ++slot)
        {
            if (!clients[slot].sin_addr.s_addr || n.coopReady[slot].empty())
                continue;
            std::vector<uint8_t> packet;
            packet.reserve(HEADER + records.size() * RECORD);
            Put32(packet, COOP_RECORD_MAGIC);
            Put32(packet, 0);
            Put32(packet, 0);  // count
            Put32(packet, uint32_t(n.frames));
            uint32_t count = 0;
            for (const Record& r : records)
                if (n.coopReady[slot].count(r.name))
                {
                    PackRecord(packet, r);
                    count++;
                }
            if (!count)
                continue;
            packet[11] = uint8_t(count);  // at most MAX_COOP_FODDER records, under the usual MTU
            mp::net::SendTo(ntohl(clients[slot].sin_addr.s_addr), ntohs(clients[slot].sin_port), packet.data(), packet.size());
        }
    }

    // The peer's player pad ("CMI1", sequence, the 12-byte XINPUT_GAMEPAD as its game read it): the
    // client's on the host, the host's player 1 on the client.
    // A player's pad ("CMI2", its slot, sequence, the 12-byte XINPUT_GAMEPAD as its game read it). The
    // host learns the client's address from it and passes it on to the other clients.
    void ReceivePad(Net& n, const uint8_t* buffer, int got, const sockaddr_in& from, uint64_t arrivedAt)
    {
        if (got < 20 + int(sizeof(XINPUT_GAMEPAD)) || Get32(buffer) != INPUT_MAGIC)
            return;
        uint32_t slot = Get32(buffer + 4), sequence = Get32(buffer + 8);
        if (slot >= n.players || slot == n.slot)
            return;
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            if (n.role == Role::Host && n.lobbyClient[slot] && !SameAddress(from, n.clients[slot]))
                return;  // not that player's machine
            if (sequence <= n.padSequence[slot] && n.padSequence[slot] - sequence < 1000)
                return;  // late or duplicated
            uint64_t now = arrivedAt ? arrivedAt : mp::NowMs();
            n.padSequence[slot] = sequence;
            uint16_t before = n.remotePad[slot].wButtons;
            memcpy(&n.remotePad[slot], buffer + 12, sizeof(XINPUT_GAMEPAD));
            for (int i = 0; i < 2; ++i)
            {
                uint32_t bits = Get32(buffer + 12 + sizeof(XINPUT_GAMEPAD) + i * 4);
                memcpy(&n.remoteForward[slot][i], &bits, 4);
            }
            bool hasV2 = got >= int(PAD_PACKET_V2);
            uint32_t sendMs = hasV2 ? Get32(buffer + PAD_PACKET) : uint32_t(now);
            uint8_t logCount = hasV2 ? std::min<uint8_t>(buffer[PAD_PACKET + 4], 4) : 0;
            uint8_t vflags = hasV2 ? buffer[PAD_PACKET + 5] : 0;
            uint16_t logHead = hasV2 ? Get16(buffer + PAD_PACKET + 6) : 0;
            if (got >= int(PAD_PACKET))
            {
                float newPos[3];
                for (int i = 0; i < 3; ++i)
                {
                    uint32_t bits = Get32(buffer + 20 + sizeof(XINPUT_GAMEPAD) + i * 4);
                    memcpy(&newPos[i], &bits, 4);
                }
                uint32_t flags = Get32(buffer + 32 + sizeof(XINPUT_GAMEPAD));
                bool newInPlay = (flags & 1) != 0;
                bool newRiding = (flags & 2) != 0;
                bool newAirborne = ((flags & 4) != 0) || ((vflags & 1) != 0);
                uint64_t prevAt = n.remotePosAt[slot];
                uint64_t dtMs = 0;
                if (hasV2 && n.haveRemoteSendMs[slot])
                {
                    uint32_t sDt = sendMs - n.remoteSendMs[slot];
                    if (sDt >= 5 && sDt <= 250)
                        dtMs = sDt;
                }
                else if (prevAt && now > prevAt)
                {
                    uint64_t aDt = now - prevAt;
                    if (aDt >= 10 && aDt <= 250)
                        dtMs = aDt;
                }
                if (newInPlay && n.remoteInPlay[slot] && newRiding == n.remoteRiding[slot] && dtMs >= 5 && dtMs <= 250)
                {
                    float invDt = 1000.0f / float(dtMs);
                    float vx = (newPos[0] - n.remotePos[slot][0]) * invDt;
                    float vy = (newPos[1] - n.remotePos[slot][1]) * invDt;
                    float vz = (newPos[2] - n.remotePos[slot][2]) * invDt;
                    if (vx * vx + vz * vz <= 18.0f * 18.0f)
                    {
                        n.remoteVel[slot][0] = n.remoteVel[slot][0] * 0.5f + vx * 0.5f;
                        n.remoteVel[slot][1] = n.remoteVel[slot][1] * 0.5f + vy * 0.5f;
                        n.remoteVel[slot][2] = n.remoteVel[slot][2] * 0.5f + vz * 0.5f;
                    }
                    else
                        memset(n.remoteVel[slot], 0, sizeof(n.remoteVel[slot]));
                }
                else if (!newInPlay || !prevAt || now - prevAt > 250 || newRiding != n.remoteRiding[slot])
                {
                    memset(n.remoteVel[slot], 0, sizeof(n.remoteVel[slot]));
                }
                if (!hasV2 && !(flags & 4))
                    newAirborne = std::abs(n.remoteVel[slot][1]) > 1.5f;
                if (newAirborne)
                    n.remoteGroundedSince[slot] = 0;
                else if (n.remoteAirborne[slot] || !n.remoteGroundedSince[slot])
                    n.remoteGroundedSince[slot] = now;
                n.remoteAirborne[slot] = newAirborne;
                memcpy(n.remotePos[slot], newPos, sizeof(newPos));
                n.remoteInPlay[slot] = newInPlay;
                n.remoteRiding[slot] = newRiding;
                n.remotePosAt[slot] = now;
                if (hasV2)
                {
                    n.remoteSendMs[slot] = sendMs;
                    n.haveRemoteSendMs[slot] = true;
                }
            }
            // Edge-preserving button queue: push every distinct button/trigger transition so quick taps
            // and double-jump release edges are never swallowed by multi-packet drains.
            if (hasV2 && logCount > 0)
            {
                if (!n.haveBtnSerial[slot])
                {
                    n.haveBtnSerial[slot] = true;
                    n.remoteBtnSerial[slot] = logHead;
                    n.remoteBtnQueue[slot].clear();
                    n.remoteBtnShown[slot] = { n.remotePad[slot].wButtons, n.remotePad[slot].bLeftTrigger, n.remotePad[slot].bRightTrigger, sendMs };
                    n.remoteBtnShownAt[slot] = now;
                }
                else
                {
                    for (int i = int(logCount) - 1; i >= 0; --i)
                    {
                        uint16_t serial = uint16_t(logHead - uint16_t(i));
                        if (!SerialNewer(serial, n.remoteBtnSerial[slot]))
                            continue;
                        const uint8_t* e = buffer + PAD_PACKET + 8 + i * 6;
                        uint16_t msAgo = Get16(e);
                        uint16_t b = Get16(e + 2);
                        uint8_t lt = e[4], rt = e[5];
                        n.remoteBtnQueue[slot].push_back({ b, lt, rt, sendMs - uint32_t(msAgo) });
                        n.remoteBtnSerial[slot] = serial;
                    }
                }
            }
            else if (n.remotePad[slot].wButtons != before)
            {
                n.remoteBtnQueue[slot].push_back({ n.remotePad[slot].wButtons, n.remotePad[slot].bLeftTrigger, n.remotePad[slot].bRightTrigger, sendMs });
            }
            if (n.remoteBtnQueue[slot].size() > 8)
            {
                while (n.remoteBtnQueue[slot].size() > 2)
                    n.remoteBtnQueue[slot].pop_front();
            }
            if (mp::Trace() && n.remotePad[slot].wButtons != before)
                Log("[mp] pad in t=%llu slot %u buttons %04X", (unsigned long long)now, slot + 1,
                    n.remotePad[slot].wButtons);
            n.remotePadAt[slot] = now;
            n.padPackets++;
            if (n.role == Role::Host)
                n.clients[slot] = from;
        }
        if (n.role == Role::Host)
            SendToPeers(n, buffer, size_t(got), slot);
    }

    // A client's HIT packet: queued for ApplyHits (once per sequence).
    void ReceiveHit(Net& n, const uint8_t* buffer, int got, const sockaddr_in& from)
    {
        uint32_t slot = Get32(buffer + 4), sequence = Get32(buffer + 8);
        if (got < int(HIT_PACKET) || slot == 0 || slot >= n.players || slot >= mp::MAX_PLAYERS)
            return;
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            if (n.lobbyClient[slot] && !SameAddress(from, n.clients[slot]))
                return;  // not that player's machine
        }
        std::deque<uint32_t>& done = n.hitsDone[slot];
        if (std::find(done.begin(), done.end(), sequence) != done.end())
            return;
        done.push_back(sequence);
        if (done.size() > 64)
            done.pop_front();
        Net::Hit hit;
        hit.slot = slot;
        hit.name = (uint64_t(Get32(buffer + 12)) << 32) | Get32(buffer + 16);
        uint32_t bits = Get32(buffer + 20);
        memcpy(&hit.delta, &bits, 4);
        bits = Get32(buffer + 24);
        memcpy(&hit.strength, &bits, 4);
        if (hit.delta < 0 && hit.delta > -1000.0f)
            n.hits.push_back(hit);
    }

    void SendJack(Net& n, uint32_t action, uint64_t titanName)
    {
        if (n.role == Role::None || !titanName)
            return;
        std::vector<uint8_t> packet;
        Put32(packet, JACK_MAGIC);
        Put32(packet, n.slot);
        Put32(packet, ++n.jackSequence);
        Put32(packet, action);
        Put32(packet, uint32_t(titanName >> 32));
        Put32(packet, uint32_t(titanName));
        for (int copy = 0; copy < 2; ++copy)
            SendToPeers(n, packet.data(), packet.size());
    }

    void ReceiveJack(Net& n, const uint8_t* buffer, int got, const sockaddr_in& from)
    {
        if (got < int(JACK_PACKET))
            return;
        uint32_t slot = Get32(buffer + 4), sequence = Get32(buffer + 8), action = Get32(buffer + 12);
        uint64_t titanName = (uint64_t(Get32(buffer + 16)) << 32) | Get32(buffer + 20);
        if (slot >= mp::MAX_PLAYERS || slot == n.slot || !titanName)
            return;
        if (n.role == Role::Host)
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            if (n.lobbyClient[slot] && !SameAddress(from, n.clients[slot]))
                return;
        }
        std::deque<uint32_t>& done = n.jacksDone[slot];
        if (std::find(done.begin(), done.end(), sequence) != done.end())
            return;
        done.push_back(sequence);
        if (done.size() > 64)
            done.pop_front();
        if (n.role == Role::Host)
            SendToPeers(n, buffer, size_t(got), slot);
        if (action == JACK_END)
        {
            // Cancel any pending START for this slot so an old mount retry cannot re-mount after dismount.
            std::erase_if(n.jackEvents, [&](const Net::JackEvent& e) { return e.slot == slot && e.action == JACK_START; });
        }
        n.jackEvents.push_back({ slot, action, titanName, mp::NowMs(), 0, 0 });
    }

    void ApplyJacks(PPCContext& ctx, uint8_t* base, Net& n)
    {
        uint64_t now = mp::NowMs();
        // Self-healing dismount: if a remote player's copy is still riding a titan while its owner's pad
        // reports on-foot for >1.5 s (e.g. a lost JACK_END packet or an unintended mirrored-B mount), dismount it.
        for (uint32_t slot = 0; slot < n.players && slot < mp::MAX_PLAYERS; ++slot)
        {
            uint32_t index = LocalIndex(n.slot, slot);
            if (!index)
                continue;
            uint32_t riding = JackedTitanOfPlayer(n, index);
            bool ownerRiding = false;
            uint64_t ownerAt = 0;
            {
                std::lock_guard<std::mutex> lock(n.padMutex);
                ownerRiding = n.remoteRiding[slot];
                ownerAt = n.remotePosAt[slot];
            }
            if (riding && ownerAt && now - ownerAt <= 1500 && !ownerRiding)
            {
                if (!n.remoteNotRidingSince[slot])
                    n.remoteNotRidingSince[slot] = now;
                else if (now - n.remoteNotRidingSince[slot] >= 1500)
                {
                    n.remoteNotRidingSince[slot] = 0;
                    if (uint32_t crashJb = FindJackingBehaviour(n, PlayerActor(index)))
                    {
                        n.applyingJack = true;
                        PPCContext call = ctx;
                        call.r3.u64 = crashJb;
                        sub_821212C8(call, base);
                        n.applyingJack = false;
                        Log("[mp] %s: auto-dismounted remote slot %u from titan %08X (owner on foot)",
                            n.role == Role::Host ? "host" : "client", slot + 1, uint32_t(NameOf(riding)));
                    }
                }
            }
            else
                n.remoteNotRidingSince[slot] = 0;
        }

        if (n.jackEvents.empty())
            return;
        std::unordered_map<uint64_t, uint32_t> byName;
        for (uint32_t actor : Actors())
            byName[NameOf(actor)] = actor;

        std::vector<Net::JackEvent> remaining;
        for (Net::JackEvent& ev : n.jackEvents)
        {
            if (now - ev.queuedAt > 2000 || ev.tries >= 10)
                continue;
            if (ev.lastTryAt && now - ev.lastTryAt < 100)
            {
                remaining.push_back(ev);
                continue;
            }
            ev.lastTryAt = now;
            ev.tries++;

            if (ev.action == JACK_STUN)
            {
                auto it = byName.find(ev.titanName);
                if (it == byName.end())
                {
                    remaining.push_back(ev);
                    continue;
                }
                if (uint32_t titanJb = FindJackingBehaviour(n, it->second); titanJb && LoadBE32(titanJb + 1116) != 2)
                {
                    n.applyingJack = true;
                    PPCContext call = ctx;
                    call.r3.u64 = titanJb;
                    call.f1.f64 = -1.0e9;
                    __imp__sub_8211FD78(call, base);
                    n.applyingJack = false;
                    Log("[mp] %s: synced stun on titan %08X (from slot %u)",
                        n.role == Role::Host ? "host" : "client", uint32_t(ev.titanName), ev.slot + 1);
                }
                continue;
            }

            uint32_t index = LocalIndex(n.slot, ev.slot);
            if (!index)
                continue;
            uint32_t crashActor = PlayerActor(index);
            if (!GuestPointer(crashActor))
            {
                remaining.push_back(ev);
                continue;
            }

            if (ev.action == JACK_END)
            {
                uint32_t riding = JackedTitanOfActor(n, crashActor);
                if (!riding)
                    continue;
                if (uint32_t crashJb = FindJackingBehaviour(n, crashActor))
                {
                    n.applyingJack = true;
                    PPCContext call = ctx;
                    call.r3.u64 = crashJb;
                    sub_821212C8(call, base);
                    n.applyingJack = false;
                    Log("[mp] %s: synced jack END slot %u (titan %08X)",
                        n.role == Role::Host ? "host" : "client", ev.slot + 1, uint32_t(ev.titanName));
                }
                continue;
            }

            if (ev.action == JACK_START)
            {
                auto it = byName.find(ev.titanName);
                if (it == byName.end())
                {
                    remaining.push_back(ev);
                    continue;
                }
                uint32_t titanActor = it->second;
                if (JackedTitanOfActor(n, crashActor) == titanActor)
                    continue;  // already mounted via mirrored input

                // Force titan stunned if not already so StartJacking message is accepted.
                if (uint32_t titanJb = FindJackingBehaviour(n, titanActor); titanJb && LoadBE32(titanJb + 1116) != 2)
                {
                    n.applyingJack = true;
                    PPCContext call = ctx;
                    call.r3.u64 = titanJb;
                    call.f1.f64 = -1.0e9;
                    __imp__sub_8211FD78(call, base);
                    n.applyingJack = false;
                }

                // Bring remote Crash close to the titan if it drifted apart before mounting.
                uint32_t cxf = LoadBE32(crashActor + 44), txf = LoadBE32(titanActor + 44);
                if (GuestPointer(cxf) && GuestPointer(txf))
                {
                    float dx = LoadF(cxf + 48) - LoadF(txf + 48), dz = LoadF(cxf + 56) - LoadF(txf + 56);
                    if (dx * dx + dz * dz > 4.0f)
                        TeleportPlayer(ctx, base, crashActor, LoadF(txf + 48), LoadF(txf + 52) + 0.2f, LoadF(txf + 56) + 0.8f);
                }

                uint32_t crashJb = FindJackingBehaviour(n, crashActor);
                if (!crashJb)
                {
                    remaining.push_back(ev);
                    continue;
                }
                n.applyingJack = true;
                uint64_t origName = NameOf(titanActor);
                PPCContext call = ctx;
                call.r3.u64 = crashJb;
                call.r4.u64 = titanActor;
                __imp__sub_82120C08(call, base);
                uint64_t newRaw = RawNameOf(titanActor);
                if (newRaw != origName)
                    n.origNames[titanActor] = { origName, newRaw };
                n.applyingJack = false;

                bool ok = JackedTitanOfActor(n, crashActor) == titanActor;
                Log("[mp] %s: synced jack START slot %u -> titan %08X (ok=%d, try=%d)",
                    n.role == Role::Host ? "host" : "client", ev.slot + 1, uint32_t(ev.titanName), ok ? 1 : 0, ev.tries);
                if (!ok)
                    remaining.push_back(ev);
            }
        }
        n.jackEvents = std::move(remaining);
    }

    void HostReceive(Net& n)
    {
        uint8_t buffer[256];
        for (;;)
        {
            sockaddr_in from{};
            int got = 0;
            uint64_t arrivedAt = 0;
            if (!PopPacket(n, buffer, sizeof(buffer), got, from, &arrivedAt))
                break;
            uint32_t magic = got >= 4 ? Get32(buffer) : 0;
            if (magic == HIT_MAGIC)
                ReceiveHit(n, buffer, got, from);
            else if (magic == JACK_MAGIC)
                ReceiveJack(n, buffer, got, from);
            else if (magic == COOP_READY_MAGIC && got >= 12)
            {
                uint32_t slot = Get32(buffer + 4), count = Get32(buffer + 8);
                if (slot == 0 || slot >= n.players || count > MAX_COOP_FODDER || got != int(12 + 8 * count))
                    continue;
                std::lock_guard<std::mutex> lock(n.padMutex);
                if (!SameAddress(n.clients[slot], from))
                    continue;
                auto& ready = n.coopReady[slot];
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint8_t* p = buffer + 12 + 8 * i;
                    uint64_t id = (uint64_t(Get32(p)) << 32) | Get32(p + 4);
                    if (n.coopActors.count(id))
                        ready.insert(id);
                }
            }
            else
                ReceivePad(n, buffer, got, from, arrivedAt);
        }
    }

    // The clients' hits, on the host's actors of those names, dealt by those players' copies here.
    void ApplyHits(PPCContext& ctx, uint8_t* base, Net& n)
    {
        if (n.hits.empty())
            return;
        std::unordered_map<uint64_t, uint32_t> byName;
        for (uint32_t actor : Actors())
            byName[NameOf(actor)] = actor;
        for (const Net::Hit& hit : n.hits)
        {
            auto it = byName.find(hit.name);
            uint32_t damageable = it == byName.end() ? 0 : FindDamageable(n, it->second);
            if (!damageable)
            {
                if (mp::Trace())
                    Log("[mp] host: hit from slot %u on %08X: no such actor here", hit.slot + 1, uint32_t(hit.name));
                continue;
            }
            float hitpoints = LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS));
            if (hitpoints <= 0)
                continue;  // already down (another player's hit)
            // A stage further on here (the other players' hits): the hit was strong enough on its machine only
            // (a big mojo plant's last stage needs a titan; a crash's hit landed there broke it whole).
            if (float needs = LoadF(damageable + DAMAGEABLE_STRENGTH); needs > hit.strength + 0.01f)
            {
                if (mp::Trace())
                    Log("[mp] host: hit from slot %u on %08X refused (needs %.0f here, %.0f there)", hit.slot + 1,
                        uint32_t(hit.name), needs, hit.strength);
                continue;
            }
            n.applyingHit = true;
            n.hitSlot = hit.slot;
            LandHit(ctx, base, damageable, double(hit.delta), ActivePlayerActor(n, LocalIndex(n.slot, hit.slot)));
            n.applyingHit = false;
            n.hitSlot = ~0u;
            n.hitsApplied++;
            if (mp::Trace())
                Log("[mp] host: hit from slot %u on %08X for %.1f (hitpoints %.1f)", hit.slot + 1, uint32_t(hit.name), -hit.delta, hitpoints);
        }
        n.hits.clear();
    }

    // The names Lua gives what is spawned without one (the objectives' pre-spawned pools, accessories, drops,
    // pickups: GenerateObject -> GenerateObjectWithoutGenerator -> CreateGeneratorSpawnName) are the template's
    // and objectManager.nextID, the number of script objects this machine has made so far: not the same on two
    // machines (each loads the other players' skins, their menus differ), so the host's records of them found
    // no actor of that name on a client. Online every machine names them after the template, where it was
    // spawned (rounded to a unit) and how many of those this level has spawned there:
    // "Accessories_cbt_chiratta_scientist_m22_63_382_mp1". The game's own names (a spawn given one) stay. The
    // DO_SpawnEnemy enemies' ids (actor +8) do not come from this name: they are the same either way.
    // Installed before the objectives' first update of each level (the counts start again) and checked
    // again every 2 s (a script that defines the function again). CRASH_MP_SPAWN_NAMES=0 (tests): the game's names.
    uint32_t g_levelSerial = 0;

    // NewObjective runs while the level script builds its action lists. Add extras immediately before the
    // stock group-empty wait, so the spawn pool, group bookkeeping and objective resets all see them.
    void InstallCoopSpawns(PPCContext& ctx, uint8_t* base, Net& n)
    {
        std::string code = std::string("local percent = ") +
            std::to_string(ScalingFor(n) ? (n.players == 2 ? 33 : n.players == 3 ? 50 : 100) : 0) +
            R"lua(
            if mp_coop_objective and NewObjective == mp_coop_objective.wrapper then
              NewObjective = mp_coop_objective.original
            end
            mp_coop_objective = nil
            if percent == 0 or type(NewObjective) ~= "function" then return end

            local original = NewObjective
            local fodder = {
              ["Characters:Chiratta"] = true, ["Characters:Koala"] = true, ["Characters:Monkey"] = true,
              ["Characters:Rabbit"] = true, ["Characters:Bratgirl"] = true
            }
            local registered = 0
            local wrapper = function(name, level, ...)
              local objective = original(name, level, unpack(arg))
              if type(level) ~= "string" or level == "" or not objective then return objective end
              local proxy, batch, group = {}, {}, nil
              local valid, wave = true, 0
              return setmetatable(proxy, { __index = function(_, method)
                local invoke = objective[method]
                if type(invoke) ~= "function" then return invoke end
                if method == "DO_SpawnEnemy" then
                  return function(_, spawnGroup, actorName, template, locator, animation, power, scripted)
                    if group == nil then group = spawnGroup end
                    -- Only verified fodder, without a name, choreography or special spawn behaviour.
                    if spawnGroup == group and actorName == "" and fodder[template]
                       and type(locator) == "string" and locator ~= "" and animation == "" and scripted == false then
                      batch[table.getn(batch) + 1] = {template, locator, power}
                    else
                      valid = false
                    end
                    return invoke(objective, spawnGroup, actorName, template, locator, animation, power, scripted)
                  end
                end
                return function(_, ...)
                  if method == "WAIT_NumActorsInGroup" or method == "WAIT_EnemyGroupDead" then
                    local waitGroup, remaining = arg[1], arg[2]
                    local count = table.getn(batch)
                    local empty = method == "WAIT_EnemyGroupDead" or remaining == 0
                    if valid and empty and group == waitGroup and count >= 2 and count <= 8 then
                      wave = wave + 1
                      local extra = math.min(math.floor((count * percent + 50) / 100), 4, 16 - registered)
                      for i = 1, extra do
                        local spawn = batch[i]
                        objective:DO_SpawnEnemy(group, "mp_coop_fodder_" .. name .. "_" .. wave .. "_" .. i,
                                                spawn[1], spawn[2], "", spawn[3], false)
                      end
                      registered = registered + extra
                    end
                  end
                  batch, group, valid = {}, nil, true
                  return invoke(objective, unpack(arg))
                end
              end })
            end
            mp_coop_objective = { original = original, wrapper = wrapper }
            NewObjective = wrapper
            )lua";
        std::string error;
        if (!dev::RunLua(ctx, base, code.c_str(), "mp_coop_spawns", &error))
            Log("[mp] co-op spawn setup: %s", error.c_str());
    }

    void SpawnNames(PPCContext& ctx, uint8_t* base)
    {
        static const bool off = [] {
            const char* e = getenv("CRASH_MP_SPAWN_NAMES");
            return e && !strcmp(e, "0");
        }();
        if (off)
            return;
        static uint32_t serial = ~0u;
        static uint64_t lastCheck = 0;
        uint64_t now = mp::NowMs();
        bool reset = serial != g_levelSerial;
        if (!reset && now - lastCheck < 2000)
            return;
        lastCheck = now;
        std::string code = std::string("local s = mp_spawn or {} mp_spawn = s ") + (reset ? "s.count = {} " : "") +
                           "s.count = s.count or {} s.trace = " + (mp::Trace() ? "true" : "false") + R"lua(
            if GenerateObjectWithoutGenerator ~= s.wrapped then
              local original = GenerateObjectWithoutGenerator
              local function n(v)
                local r = math.floor(v + 0.5)
                if r < 0 then return "m" .. tostring(0 - r) end
                return tostring(r)
              end
              s.name = function(genName, position)
                local key = string.gsub(genName, ":", "_")
                if position then
                  local x, y, z = position.x, position.y, position.z
                  if type(x) == "number" and type(y) == "number" and type(z) == "number" then
                    key = key .. "_" .. n(x) .. "_" .. n(y) .. "_" .. n(z)
                  end
                end
                local c = (s.count[key] or 0) + 1
                s.count[key] = c
                return key .. "_mp" .. tostring(c)
              end
              s.wrapped = function(genName, spawner, parent, spawnName, position, rotation, scale)
                if (not spawnName or spawnName == 0 or spawnName == "") and type(genName) == "string" then
                  local ok, name = pcall(s.name, genName, position)
                  if ok and name then
                    spawnName = name
                    if s.trace then devprint("[mp] spawned as " .. name) end
                  end
                end
                return original(genName, spawner, parent, spawnName, position, rotation, scale)
              end
              GenerateObjectWithoutGenerator = s.wrapped
              if s.trace then devprint("[mp] spawn names installed") end
            end)lua";
        std::string error;
        serial = g_levelSerial;
        if (!dev::RunLua(ctx, base, code.c_str(), "mp_spawn_names", &error) && reset)
            Log("[mp] spawn names: %s", error.c_str());
    }

    // Tests: CRASH_MP_TELEPORT=x,y,z puts both of the host's players there (P2 2 units along x), once,
    // 2 s after both are on foot.
    void HostTestTeleport(PPCContext& ctx, uint8_t* base)
    {
        static float target[3];
        static int state = [] {
            const char* at = getenv("CRASH_MP_TELEPORT");
            return at && sscanf(at, "%f,%f,%f", &target[0], &target[1], &target[2]) == 3 ? 1 : 0;
        }();
        static uint64_t since;
        if (state != 1)
            return;
        uint32_t c1 = LoadBE32(CRASH_TABLE), c2 = LoadBE32(CRASH_TABLE + 4);
        if (!GuestPointer(c1) || !GuestPointer(c2) || LoadBE32(c1 + 300) != 2 || LoadBE32(c2 + 300) != 2)
            return;
        if (!since)
            since = mp::NowMs();
        if (mp::NowMs() - since < 2000)
            return;
        state = 2;
        uint32_t p1 = LoadBE32(GAME_DATABASE + 16), p2 = LoadBE32(GAME_DATABASE + 20);
        bool moved = TeleportPlayer(ctx, base, p1, target[0], target[1], target[2])
                     && TeleportPlayer(ctx, base, p2, target[0] + 2, target[1], target[2]);
        Log("[mp] test teleport of both players to (%.1f, %.1f, %.1f): %s", target[0], target[1], target[2],
            moved ? "done" : "no physics");
    }

    void HostTick(PPCContext& ctx, uint8_t* base, Net& n)
    {
        HostReceive(n);
        ApplyHits(ctx, base, n);
        ApplyJacks(ctx, base, n);
        HostTestTeleport(ctx, base);
        uint64_t now = mp::NowMs();
        n.frames++;
        // Subtract 3 ms tolerance so a 30 FPS host (32-34 ms integer frame ticks) sends at a steady
        // 30 Hz instead of skipping every second frame when a frame lands on 32 ms.
        uint64_t interval = n.hz > 0 ? uint64_t(1000 / n.hz) : 33;
        if (interval > 4)
            interval -= 3;
        if (now - n.lastSend < interval)
            return;
        n.lastSend = now;
        bool full = now - n.lastFull >= 1000;
        if (full)
        {
            n.lastFull = now;
            std::erase_if(n.brokenUntil, [&](const auto& b) { return now >= b.second + 1000; });
            // Publish host's unlocked moves bitmask (0x824A8278, 44 int32 entries, -1 = end) and max HP to clients.
            uint32_t movesMask = 0;
            for (uint32_t i = 0; i < 44; ++i)
            {
                int32_t move = int32_t(LoadBE32(0x824A8278 + 4 * i));
                if (move < 0)
                    break;
                if (move < 32)
                    movesMask |= 1u << uint32_t(move);
            }
            float p1Max = mp::PlayerMaxHitpoints(0);
            uint16_t maxHp = p1Max >= 10.0f && p1Max <= 1000.0f ? uint16_t(p1Max + 0.5f) : 0;
            mp::lobby::SetHostProgress(movesMask, maxHp);
        }

        std::vector<uint32_t> actors = Actors();
        n.lastActorCount = actors.size();
        std::vector<uint8_t> packet;
        std::vector<Record> coopRecords;
        uint32_t count = 0;
        auto begin = [&] {
            packet.clear();
            Put32(packet, MAGIC);
            Put32(packet, 0);  // the sequence (Flush)
            Put32(packet, 0);
            Put32(packet, uint32_t(n.frames));
            count = 0;
        };
        begin();
        for (uint32_t actor : actors)
        {
            Record r;
            if (!Read(ctx, base, actor, r))
                continue;
            // What a client uses: the players' hitpoints, the characters' transforms (IsCharacter) and the
            // hitpoints of whatever can be hit (a breakable's 0).
            if (!(r.flags & 1) && r.hitpoints < 0 && !IsCharacter(actor))
                continue;
            if (r.flags & RECORD_COOP_FODDER)
            {
                if (r.hitpoints == 0)
                    n.coopDeaths[r.name] = r;
                else if (!n.coopDeaths.count(r.name))
                    coopRecords.push_back(r);
                continue;
            }
            auto it = n.sent.find(r.name);
            if (!full && it != n.sent.end() && !Changed(it->second, r))
                continue;
            n.sent[r.name] = r;
            PackRecord(packet, r);
            n.records++;
            if (++count == (MAX_PACKET - HEADER) / RECORD)
            {
                Flush(n, packet, count);
                begin();
            }
        }
        Flush(n, packet, count);
        if (full)
            for (const auto& [id, r] : n.coopDeaths)
                coopRecords.push_back(r);
        SendCoopRecords(n, coopRecords);
        n.snapshots++;
        if (mp::Trace() && now - n.lastSyncTrace >= 250)
        {
            n.lastSyncTrace = now;
            TracePlayers("host", now);
            if (n.frames % 2)
                TraceEnemies("host", now);
        }

        if (now - n.lastStats >= 5000)
        {
            double seconds = n.lastStats ? (now - n.lastStats) / 1000.0 : 5.0;
            Log("[mp] host: %zu actors in the stream manager, %.1f snapshots/s, %.1f records/s, %.1f packets/s, "
                "%.1f KB/s (%.1f kbit/s) raw; compact estimate %.1f KB/s; client pad %.1f packets/s, buttons %04X",
                n.lastActorCount, n.snapshots / seconds, n.records / seconds, n.packets / seconds, n.bytes / seconds / 1024,
                n.bytes * 8 / seconds / 1000, (n.records * 24.0 + n.packets * 36.0) / seconds / 1024,
                n.padPackets / seconds, n.remotePad[1].wButtons);
            n.padPackets = 0;
            n.lastStats = now;
            n.snapshots = n.records = n.packets = n.bytes = 0;
        }
    }

    void ClientReceive(Net& n)
    {
        uint8_t buffer[2048];
        for (;;)
        {
            sockaddr_in from{};
            int got = 0;
            uint64_t arrivedAt = 0;
            if (!PopPacket(n, buffer, sizeof(buffer), got, from, &arrivedAt))
                break;
            if (!SameAddress(from, n.peer))
                continue;  // only the host's (it passes the other clients' pads on)
            if (got >= int(STAGE_PACKET) && Get32(buffer) == STAGE_MAGIC)
            {
                uint32_t sequence = Get32(buffer + 4);
                if (Get32(buffer + 8) == n.slot ||
                    std::find(n.stagesDone.begin(), n.stagesDone.end(), sequence) != n.stagesDone.end())
                    continue;
                n.stagesDone.push_back(sequence);
                if (n.stagesDone.size() > 64)
                    n.stagesDone.pop_front();
                Net::Stage stage;
                stage.name = (uint64_t(Get32(buffer + 12)) << 32) | Get32(buffer + 16);
                uint32_t bits = Get32(buffer + 20);
                memcpy(&stage.strength, &bits, 4);
                n.stages.push_back(stage);
                continue;
            }
            if (got >= int(JACK_PACKET) && Get32(buffer) == JACK_MAGIC)
            {
                ReceiveJack(n, buffer, got, from);
                continue;
            }
            bool coop = got >= int(HEADER) && Get32(buffer) == COOP_RECORD_MAGIC;
            if (got < int(HEADER) || (!coop && Get32(buffer) != MAGIC))
            {
                ReceivePad(n, buffer, got, from, arrivedAt);
                continue;
            }
            uint32_t sequence = Get32(buffer + 4), count = Get32(buffer + 8);
            if (!coop)
            {
                if (n.lastSequence && sequence > n.lastSequence + 1)
                    n.lost += sequence - n.lastSequence - 1;
                if (sequence > n.lastSequence)
                    n.lastSequence = sequence;
            }
            n.lastPacketAt = mp::NowMs();
            const uint8_t* p = buffer + HEADER;
            for (uint32_t i = 0; i < count && p + RECORD <= buffer + got; ++i, p += RECORD)
            {
                Record r;
                r.name = (uint64_t(Get32(p)) << 32) | Get32(p + 4);
                r.frame = Get32(buffer + 12);
                if (coop)
                {
                    auto previous = n.latest.find(r.name);
                    if (previous != n.latest.end() && int32_t(r.frame - previous->second.frame) < 0)
                        continue;
                }
                for (int k = 0; k < 12; ++k)
                {
                    uint32_t bits = Get32(p + 8 + k * 4);
                    memcpy(&r.m[k], &bits, 4);
                }
                uint32_t bits = Get32(p + 56);
                memcpy(&r.hitpoints, &bits, 4);
                r.flags = Get32(p + 60);
                r.at = mp::NowMs();
                n.latest[r.name] = r;
                n.received++;
            }
        }
    }

    void DrainNetwork(Net& n)
    {
        if (n.role == Role::Host)
            HostReceive(n);
        else if (n.role == Role::Client)
            ClientReceive(n);
    }

    // After the client's own actor update: every mirrored actor gets the host's transform.
    void ClientApply(PPCContext& ctx, uint8_t* base, Net& n)
    {
        if (n.latest.empty())
            return;
        // An actor the host removed (a dead enemy, a pickup taken) is no longer in its snapshots.
        if (uint64_t now = mp::NowMs(); now - n.lastPrune >= 500)
        {
            n.lastPrune = now;
            std::erase_if(n.latest, [now](const auto& e) { return now - e.second.at > RECORD_KEEP_MS; });
        }
        // The client plays its own slot as player 1: the host's record of player index g (slot g) goes on
        // this machine's player LocalIndex(slot, g); the players have the same names everywhere.
        uint32_t players[mp::MAX_PLAYERS];
        uint64_t playerNames[mp::MAX_PLAYERS];
        for (uint32_t i = 0; i < mp::MAX_PLAYERS; ++i)
        {
            players[i] = i < n.players ? PlayerActor(i) : 0;
            playerNames[i] = players[i] ? NameOf(players[i]) : 0;
        }
        // The local actors from the live room lists, every frame: an actor the game removed (an enemy
        // killed, a pickup taken) must not get the host's transform written into its freed memory.
        n.local.clear();
        for (uint32_t actor : Actors())
            n.local[NameOf(actor)] = actor;
        uint64_t now = mp::NowMs();
        if (!n.coopActors.empty() && now - n.lastCoopReady >= 200)
        {
            n.lastCoopReady = now;
            std::vector<uint8_t> packet;
            Put32(packet, COOP_READY_MAGIC);
            Put32(packet, n.slot);
            Put32(packet, uint32_t(n.coopActors.size()));
            for (uint64_t id : n.coopActors)
            {
                Put32(packet, uint32_t(id >> 32));
                Put32(packet, uint32_t(id));
            }
            SendToPeers(n, packet.data(), packet.size());
        }
        // The host's stages (another player's hit took an actor to 0): landed here as that hit, once each; the
        // records' 0 for it (BROKEN_HOLD_MS) is then not applied again.
        for (const Net::Stage& stage : n.stages)
        {
            uint64_t name = stage.name;
            auto it = n.local.find(name);
            uint32_t damageable = it == n.local.end() ? 0 : FindDamageable(n, it->second);
            float hitpoints = damageable ? LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)) : 0.0f;
            if (hitpoints <= 0 || LoadF(damageable + DAMAGEABLE_STRENGTH) > stage.strength + 0.01f)
                continue;  // down already, or a stage further on here
            n.brokenAt[name] = mp::NowMs();
            // The breakable takes its stage from the 0 a moment later: the records' 1 written first left it a
            // stage behind (its last stage never came, and a crash's hit broke it there).
            n.predictedUntil[name] = mp::NowMs() + PREDICTED_MS;
            n.applyingHitpoints = true;
            LandHit(ctx, base, damageable, -double(hitpoints), 0);
            n.applyingHitpoints = false;
            n.hitpointsApplied++;
            if (mp::Trace())
                Log("[mp] client: %08X's next stage (host)", uint32_t(name));
        }
        n.stages.clear();
        // Players run on their own inputs here (input mirroring) and their positions come from their own
        // machines (CorrectRemotePlayers): the host's records give them only their hitpoints.
        for (auto& [recordName, r] : n.latest)
        {
            uint64_t name = recordName;
            int player = -1;  // local index of the player this record drives
            for (uint32_t g = 0; g < n.players; ++g)
                if (playerNames[g] && name == playerNames[g])
                {
                    player = int(LocalIndex(n.slot, g));
                    name = playerNames[player];
                    break;
                }
            if (player < 0 && r.flags & 1)
                continue;  // a player this machine has not spawned (yet)
            auto it = n.local.find(name);
            if (it == n.local.end())
            {
                if (r.flags & RECORD_COOP_FODDER)
                {
                    // A zero can outlive the local body. A living record is sent after this client
                    // has announced its matching spawn.
                    if (r.hitpoints == 0)
                        continue;
                    n.coopMissing++;
                }
                n.missing++;
                continue;
            }
            uint32_t xform = LoadBE32(it->second + 44);
            if (!xform)
                continue;
            if (player >= 0)
            {
                // A player not on foot (not shown yet) is the game's to move.
                if (!mp::PlayerOnFoot(uint32_t(player)))
                    continue;
                uint32_t index = uint32_t(player);
                // The players' hitpoints are the host's too (so a knock-out comes on every machine), except
                // while one is knocked out here or just back (the host's record may still say 0).
                n.recordHitpoints[index] = r.hitpoints;
                if (!mp::HitpointsHeld(index))
                    ApplyHitpoints(ctx, base, n, it->second, r, name, true);
                continue;
            }
            if (IsCharacter(it->second))
            {
                // A titan currently ridden by any player is driven by its rider's mirrored pad + owner position
                // (CorrectRemotePlayers / Steer), never overwritten as an AI-driven enemy by ClientApply.
                bool riddenByPlayer = false;
                for (uint32_t pi = 0; pi < n.players && pi < mp::MAX_PLAYERS; ++pi)
                    if (JackedTitanOfPlayer(n, pi) == it->second)
                    {
                        riddenByPlayer = true;
                        break;
                    }
                if (!riddenByPlayer)
                {
                    // How far this machine's own update had taken it from the host's place (stats).
                    // The transform alone only moved the picture: the client's own physics kept the character where its
                    // AI took it (up to 15 units away in a fight), and its hits, the players' hits on it and its
                    // accessories were there. Past CHARACTER_SNAP it goes to the host's place through its physics.
                    float dx = LoadF(xform + 48) - r.m[9], dy = LoadF(xform + 52) - r.m[10], dz = LoadF(xform + 56) - r.m[11];
                    float drift = std::sqrt(dx * dx + dy * dy + dz * dz);
                    n.maxDrift = std::max(n.maxDrift, drift);
                    uint64_t& snapAt = n.characterSnapAt[name];
                    // Over real internet latency (>40 ms), widen the enemy snap threshold slightly with RTT so
                    // moving enemies don't micro-teleport every 200 ms.
                    uint32_t pingMs = mp::lobby::MyPingMs();
                    float effSnap = pingMs > 40 ? std::clamp(n.characterSnap + float(pingMs) * 0.005f, n.characterSnap, 1.85f)
                                                : n.characterSnap;
                    if (drift > effSnap && r.hitpoints != 0 && mp::NowMs() - snapAt >= CHARACTER_SNAP_MS)
                        if (uint32_t physics = FindPhysics(n, it->second))
                        {
                            snapAt = mp::NowMs();
                            TeleportPhysics(ctx, base, physics, r.m[9], r.m[10], r.m[11]);
                            n.characterSnaps++;
                            if (mp::Trace() && drift > 2.0f)
                                Log("[mp] client: %08X moved %.1f to the host's (%.1f, %.1f, %.1f), hp %.1f", uint32_t(name), drift,
                                    r.m[9], r.m[10], r.m[11], r.hitpoints);
                        }
                    for (int row = 0; row < 4; ++row)
                        for (int c = 0; c < 3; ++c)
                            StoreF(xform + row * 16 + c * 4, r.m[row * 3 + c]);
                    n.applied++;
                }
            }
            ApplyHitpoints(ctx, base, n, it->second, r, name);
        }
        if (mp::Trace() && mp::NowMs() - n.lastSyncTrace >= 250)
        {
            n.lastSyncTrace = mp::NowMs();
            TracePlayers("client", n.lastSyncTrace);
            TraceEnemies("client", n.lastSyncTrace);
        }
        now = mp::NowMs();
        if (now - n.lastStats >= 5000)
        {
            const Record* player = nullptr;
            for (auto& [name, r] : n.latest)
                if (r.flags & 1)
                    player = &r;
            Log("[mp] client: %zu actors mirrored (%llu writes, %llu without a local actor), %llu records received, "
                "%u packets lost; host player at (%.1f, %.1f, %.1f); %llu player teleports; hitpoints: %llu from the "
                "host, %llu local damages dropped; characters up to %.2f off before the write, %llu moved",
                n.latest.size(), (unsigned long long)n.applied, (unsigned long long)n.missing,
                (unsigned long long)n.received, n.lost, player ? player->m[9] : 0.f, player ? player->m[10] : 0.f,
                player ? player->m[11] : 0.f, (unsigned long long)n.teleports, (unsigned long long)n.hitpointsApplied,
                (unsigned long long)n.damageDropped, n.maxDrift, (unsigned long long)n.characterSnaps);
            if (mp::Trace() && !n.coopActors.empty())
                Log("[mp] client: %zu co-op fodder IDs spawned, %llu without a local actor",
                    n.coopActors.size(), (unsigned long long)n.coopMissing);
            n.coopMissing = 0;
            n.teleports = n.hitpointsApplied = n.damageDropped = 0;
            n.maxDrift = 0;
            n.characterSnaps = 0;
            n.lastStats = now;
            n.applied = n.missing = 0;
        }
    }
}

namespace mp
{
    bool Online() { return Enabled() && N().role != Role::None; }

    uint32_t LocalPlayerActor()
    {
        if (!Enabled() || !InLevel())
            return 0;
        return ActivePlayerActor(N(), 0);
    }

    uint32_t PlayerSlot(uint32_t index) { return Online() ? SlotOf(N().slot, index) : index; }

    float PlayerHitpoints(uint32_t index)
    {
        uint32_t damageable = FindDamageable(N(), PlayerActor(index));
        return damageable ? LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)) : -1.0f;
    }

    void SetPlayerMaxHitpoints(uint32_t index, float value)
    {
        uint32_t damageable = FindDamageable(N(), PlayerActor(index));
        uint32_t max = damageable ? LoadBE32(damageable + 68) : 0, hp = damageable ? LoadBE32(damageable + DAMAGEABLE_HITPOINTS) : 0;
        if (!GuestPointer(max) || !GuestPointer(hp) || value <= 0)
            return;
        float oldMax = LoadF(max), oldHp = LoadF(hp);
        StoreF(max, value);
        if (oldHp > value)
            StoreF(hp, value);
        else if (oldMax > 0 && std::abs(oldHp - oldMax) < 0.1f && value > oldMax)
            StoreF(hp, value);
        uint32_t frac = LoadBE32(damageable + 72);
        if (GuestPointer(frac))
            StoreF(frac, std::clamp(LoadF(hp) / value, 0.0f, 1.0f));
    }

    float PlayerMaxHitpoints(uint32_t index)
    {
        uint32_t damageable = FindDamageable(N(), PlayerActor(index));
        uint32_t max = damageable ? LoadBE32(damageable + 68) : 0;
        return GuestPointer(max) ? LoadF(max) : -1.0f;
    }

    bool TeleportCrash(PPCContext& ctx, uint8_t* base, uint32_t crash, float x, float y, float z)
    {
        return TeleportPhysics(ctx, base, GuestPointer(crash) ? LoadBE32(crash + 0xDC) : 0, x, y, z);
    }

    void SendHit(Net& n, uint64_t name, float delta, float strength)
    {
        std::vector<uint8_t> packet;
        Put32(packet, HIT_MAGIC);
        Put32(packet, n.slot);
        Put32(packet, ++n.hitSequence);
        Put32(packet, uint32_t(name >> 32));
        Put32(packet, uint32_t(name));
        uint32_t bits;
        memcpy(&bits, &delta, 4);
        Put32(packet, bits);
        memcpy(&bits, &strength, 4);
        Put32(packet, bits);
        for (int copy = 0; copy < 2; ++copy)
            SendToPeers(n, packet.data(), packet.size());
    }

    void SendStage(Net& n, uint64_t name, uint32_t except, float strength)
    {
        std::vector<uint8_t> packet;
        Put32(packet, STAGE_MAGIC);
        Put32(packet, ++n.stageSequence);
        Put32(packet, except);
        Put32(packet, uint32_t(name >> 32));
        Put32(packet, uint32_t(name));
        uint32_t bits;
        memcpy(&bits, &strength, 4);
        Put32(packet, bits);
        for (int copy = 0; copy < 2; ++copy)
            SendToPeers(n, packet.data(), packet.size(), except);
    }

    bool IsPlayerActor(uint32_t actor)
    {
        for (uint32_t player : mp::PlayerActors())
            if (player == actor)
                return true;
        return false;
    }

    double Hitpoints(uint32_t damageable, double delta, uint32_t damager)
    {
        if (!Enabled())
            return delta;
        Net& n = N();
        uint32_t actor = LoadBE32(damageable + BEHAVIOUR_ACTOR);
        if (!GuestPointer(actor))
            return delta;
        n.damageables[actor] = damageable;
        if (n.role == Role::None)
            return delta;
        const CoopScaling* scaling = delta < 0 && (damager || n.applyingHit) && !n.applyingHitpoints
                                         ? ScalingFor(n) : nullptr;
        bool scaledEnemy = scaling && IsEnemy(actor) && !IsRiddenTitan(n, actor);
        if (n.role == Role::Host && scaling)
        {
            double raw = delta;
            // Keep native max HP and fractions, so absolute snapshots still drive the stock health bar.
            if (scaledEnemy)
                delta /= scaling->health;
            else if (IsEnemy(damager) && !IsRiddenTitan(n, damager) && (IsPlayerActor(actor) || IsRiddenTitan(n, actor)))
                delta *= scaling->enemyDamage;
            if (Trace() && delta != raw)
                Log("[mp] scaling: %up %s %08X damage %.3f -> %.3f", n.players, scaledEnemy ? "enemy" : "player",
                    uint32_t(NameOf(actor)), -raw, -delta);
        }
        if (Trace() && delta < 0)
            Log("[mp] %s: %08X takes %.1f (hitpoints %.1f)%s", n.role == Role::Host ? "host" : "client", uint32_t(NameOf(actor)),
                -delta, LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS)), n.applyingHitpoints ? " from the host" : "");
        // On the host a remote player's copy (where its pad and steering put it, a little off its machine's
        // place) hits nothing: its machine sends the hits its player made (HIT packets, ApplyHits). The copy
        // hit what the player missed there, or missed what it hit (the big mojo plant by the ice).
        if (n.role == Role::Host && delta < 0 && !n.applyingHit && damager && !IsPlayerActor(actor))
            for (uint32_t i = 1; i < n.players && i < MAX_PLAYERS; ++i)
                if (PlayerActor(i) == damager || JackedTitanOfPlayer(n, i) == damager)
                {
                    n.copyHitsDropped++;
                    return 0.0;
                }
        if (n.role == Role::Host && delta < 0)
        {
            float hitpoints = LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS));
            if (hitpoints > 0 && hitpoints + float(delta) <= 0)
            {
                uint64_t id = NameOf(actor);
                n.brokenUntil[id] = NowMs() + BROKEN_HOLD_MS;
                if (n.coopActors.count(id))
                {
                    Record& death = n.coopDeaths[id];
                    death.name = id;
                    death.flags = RECORD_COOP_FODDER;
                    death.hitpoints = 0;
                    uint32_t xf = LoadBE32(actor + 44);
                    if (GuestPointer(xf))
                        for (int row = 0; row < 4; ++row)
                            for (int c = 0; c < 3; ++c)
                                death.m[row * 3 + c] = LoadF(xf + row * 16 + c * 4);
                }
                if (!IsPlayerActor(actor))
                    SendStage(n, NameOf(actor), n.applyingHit && !scaledEnemy ? n.hitSlot : ~0u, LoadF(damageable + DAMAGEABLE_STRENGTH));
            }
        }
        if (n.role != Role::Client || delta >= 0 || n.applyingHitpoints)
            return delta;
        // A player the host mirrors, or an actor, takes its hits from the host's records only (a knocked-out
        // player, or one just back, keeps this machine's).
        for (uint32_t i = 0; i < MAX_PLAYERS; ++i)
            if (PlayerActor(i) == actor && HitpointsHeld(i))
                return delta;
        if (!scaledEnemy && !n.latest.count(NameOf(actor)))
            return delta;
        // This machine's player's own hit (on foot or riding a titan): it lands here now and goes to the host.
        uint32_t localActive = ActivePlayerActor(n, 0);
        if (damager && (damager == PlayerActor(0) || damager == localActive) && !IsPlayerActor(actor))
        {
            uint64_t name = NameOf(actor), now = NowMs();
            if (scaledEnemy)
            {
                // The host scales this raw hit once and publishes the result, including lethal hits.
                SendHit(n, name, float(delta), LoadF(damageable + DAMAGEABLE_STRENGTH));
                return 0.0;
            }
            n.predictedUntil[name] = now + PREDICTED_MS;
            float hitpoints = LoadF(LoadBE32(damageable + DAMAGEABLE_HITPOINTS));
            if (hitpoints > 0 && hitpoints + float(delta) <= 0)
                n.brokenAt[name] = now;  // the host's 0 for it then is this break
            SendHit(n, name, float(delta), LoadF(damageable + DAMAGEABLE_STRENGTH));
            if (Trace())
                Log("[mp] client: hit %08X for %.1f sent to the host", uint32_t(name), -delta);
            return delta;
        }
        n.damageDropped++;
        return 0.0;
    }

    double ScaleStaminaLoss(uint32_t jackingBehaviour, double delta)
    {
        if (delta >= 0 || !Enabled() || !GuestPointer(jackingBehaviour))
            return delta;
        Net& n = N();
        const CoopScaling* scaling = !n.applyingJack ? ScalingFor(n) : nullptr;
        if (!scaling)
            return delta;
        uint32_t actor = LoadBE32(jackingBehaviour + BEHAVIOUR_ACTOR);
        if (!IsEnemy(actor) || IsRiddenTitan(n, actor))
            return delta;
        double adjusted = delta / scaling->stun;
        if (Trace())
            Log("[mp] scaling: %up titan %08X stamina loss %.3f -> %.3f", n.players,
                uint32_t(NameOf(actor)), -delta, -adjusted);
        return adjusted;
    }

    void StaminaChanged(uint32_t jackingBehaviour, double delta, uint32_t stateBefore, uint32_t stateAfter)
    {
        if (!Enabled() || !GuestPointer(jackingBehaviour))
            return;
        Net& n = N();
        uint32_t actor = LoadBE32(jackingBehaviour + BEHAVIOUR_ACTOR);
        if (!GuestPointer(actor))
            return;
        n.jackings[actor] = jackingBehaviour;
        if (n.role == Role::None || n.applyingJack || delta >= 0.0)
            return;
        if (stateBefore != 2 && stateAfter == 2)
        {
            uint64_t name = NameOf(actor), now = NowMs();
            uint64_t& last = n.lastStunSent[name];
            if (!last || now - last >= 1500)
            {
                last = now;
                SendJack(n, JACK_STUN, name);
                Log("[mp] %s: titan %08X stunned -> broadcast", n.role == Role::Host ? "host" : "client", uint32_t(name));
            }
        }
    }

    // How far the players may go apart (CRASH_MP_LEASH, units on the ground; 0 = no limit, the default: the
    // leash did not play well, 2026-10-29).
    float LeashUnits()
    {
        static float units = [] {
            const char* text = getenv("CRASH_MP_LEASH");
            return text && *text ? std::max(0.0f, float(atof(text))) : 0.0f;
        }();
        return units;
    }

    // The middle (x, z) of the players in play other than `index` (none knocked out).
    bool OthersCentre(const Net& n, uint32_t index, float& x, float& z)
    {
        x = z = 0;
        int count = 0;
        for (uint32_t i = 0; i < n.players && i < MAX_PLAYERS; ++i)
        {
            uint32_t actor = i == index || !mp::PlayerOnFoot(i) || mp::HitpointsHeld(i) ? 0 : PlayerActor(i);
            uint32_t xf = actor ? LoadBE32(actor + 44) : 0;
            if (!GuestPointer(xf))
                continue;
            x += LoadF(xf + 48), z += LoadF(xf + 56), ++count;
        }
        if (!count)
            return false;
        x /= count, z /= count;
        return true;
    }

    // A remote player's copy here off (on the ground) from where its machine has it converges via
    // collision-swept horizontal soft nudge (SoftNudgePhysics, sub_82145238) + stick guidance (Steer);
    // past TELEPORT_PAST (grounded) or extreme air divergence it falls back to TeleportPlayer.
    constexpr float MOVE_STEER_FROM = 0.65f, IDLE_STEER_START = 0.45f, IDLE_STEER_STOP = 0.18f, TELEPORT_PAST = 4.0f;
    // After a cutscene: short settle window after CutscenePlaying() covers States 0-7.
    constexpr uint64_t CUTSCENE_QUIET_MS = 600;

    // Each machine moves its own player and is the one that knows where it is: every other machine's copy
    // (played on the same pad, input mirroring) follows the position the owner sends with its pad, never
    // this machine's own player. Sub-4-unit horizontal lag (including behind-lag during full-speed runs and
    // jumps, which stick steering alone cannot close) is closed smoothly via SoftNudgePhysics (ellipsoid-swept
    // move that preserves ground/air controller and jump momentum). Mid-air teleports are avoided for normal
    // jump arc phase lag so CActionTeleport never kills a jump into falling state.
    void CorrectRemotePlayers(PPCContext& ctx, uint8_t* base, Net& n)
    {
        uint64_t now = mp::NowMs();
        float dtSec = n.lastCorrectAt && now > n.lastCorrectAt ? std::clamp(float(now - n.lastCorrectAt) * 0.001f, 0.005f, 0.05f) : 0.033f;
        n.lastCorrectAt = now;
        if (cutscenes::CutscenePlaying() || now < n.quietUntil)
            return;
        for (uint32_t slot = 0; slot < n.players && slot < MAX_PLAYERS; ++slot)
        {
            uint32_t index = LocalIndex(n.slot, slot);
            float want[3], vel[3];
            bool inPlay, ownerRiding, ownerAirborne, stickActive;
            uint64_t at, ownerGroundedSince;
            {
                std::lock_guard<std::mutex> lock(n.padMutex);
                memcpy(want, n.remotePos[slot], sizeof(want));
                memcpy(vel, n.remoteVel[slot], sizeof(vel));
                inPlay = n.remoteInPlay[slot];
                ownerRiding = n.remoteRiding[slot];
                ownerAirborne = n.remoteAirborne[slot];
                stickActive = n.remotePad[slot].sThumbLX != 0 || n.remotePad[slot].sThumbLY != 0;
                at = n.remotePosAt[slot];
                ownerGroundedSince = n.remoteGroundedSince[slot];
            }
            uint32_t ridingTitan = index ? JackedTitanOfPlayer(n, index) : 0;
            uint32_t actor = index ? (ridingTitan ? ridingTitan : PlayerActor(index)) : 0;
            uint32_t xform = actor ? LoadBE32(actor + 44) : 0;
            if (!GuestPointer(xform) || !inPlay || !at || now - at > 1000 || !mp::PlayerOnFoot(index) || mp::HitpointsHeld(index))
                continue;
            // Don't nudge/teleport a remote Crash while its owner is riding a titan and we haven't mounted yet (or vice versa).
            if (ownerRiding != (ridingTitan != 0))
                continue;
            float* last = n.lastRecordPos[index];
            if (std::abs(last[0] - want[0]) + std::abs(last[1] - want[1]) + std::abs(last[2] - want[2]) > 0.05f)
            {
                memcpy(last, want, sizeof(want));
                n.recordMovedAt[index] = now;
            }
            float here[3] = {LoadF(xform + 48), LoadF(xform + 52), LoadF(xform + 56)};
            float* mine = n.lastLocalPos[index];
            if (std::abs(mine[0] - here[0]) + std::abs(mine[1] - here[1]) + std::abs(mine[2] - here[2]) > 0.05f)
            {
                memcpy(mine, here, sizeof(here));
                n.localMovedAt[index] = now;
            }
            // Extrapolate owner horizontal position by arrival age (up to 100 ms) while moving/airborne.
            float target[3] = { want[0], want[1], want[2] };
            if (stickActive || ownerAirborne)
            {
                float age = std::clamp(float(now > at ? now - at : 0) * 0.001f, 0.0f, 0.10f);
                target[0] += vel[0] * age;
                target[2] += vel[2] * age;
            }
            uint32_t physics = ActivePlayerPhysics(n, index);
            float localVy = 0.0f;
            bool copyAirborne = PhysicsAirborne(physics, &localVy);
            bool eitherAirborne = ownerAirborne || copyAirborne;

            float dx = target[0] - here[0], dy = target[1] - here[1], dz = target[2] - here[2];
            float horiz = std::sqrt(dx * dx + dz * dz);
            float dist3d = std::sqrt(dx * dx + dy * dy + dz * dz);

            // Smooth collision-swept horizontal nudge for moderate lag (0.35..TELEPORT_PAST): closes
            // behind-lag on full-speed runs and aligns ledge takeoffs without triggering CActionTeleport.
            if (physics && now - n.lastSnap[index] >= 100 && horiz > 0.35f && horiz <= TELEPORT_PAST)
            {
                float rate = eitherAirborne ? 2.6f : 4.2f;
                float maxStep = std::clamp(dtSec * rate, 0.03f, 0.14f);
                float step = std::min((horiz - 0.25f) * 0.25f, maxStep);
                if (step > 0.005f)
                {
                    if (SoftNudgePhysics(ctx, base, physics, dx / horiz * step, dz / horiz * step))
                    {
                        n.nudges++;
                        here[0] = LoadF(xform + 48);
                        here[1] = LoadF(xform + 52);
                        here[2] = LoadF(xform + 56);
                        dx = target[0] - here[0];
                        dy = target[1] - here[1];
                        dz = target[2] - here[2];
                        horiz = std::sqrt(dx * dx + dz * dz);
                        dist3d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    }
                }
            }

            bool stuck = !eitherAirborne && now - n.recordMovedAt[index] >= 1500 && now - n.localMovedAt[index] >= 1500;
            bool needTeleport = false;
            if (eitherAirborne)
            {
                // Mid-air protection: let normal jump/double-jump arcs finish instead of snapping mid-air
                // and killing jump velocity. Only hard-teleport on extreme separation or a missed ledge fall.
                bool fellBelowGroundedOwner = !ownerAirborne && (here[1] - target[1]) < -3.5f && localVy < -2.0f;
                needTeleport = horiz > 9.0f || dist3d > 11.0f || fellBelowGroundedOwner;
            }
            else
            {
                float hLimit = std::max(n.snap, TELEPORT_PAST);
                bool settled = !ownerGroundedSince || (now >= ownerGroundedSince && now - ownerGroundedSince >= 150);
                if (stuck && dist3d > 0.6f)
                    needTeleport = true;
                else if (horiz > hLimit)
                    needTeleport = true;
                else if (settled && std::abs(dy) > 2.5f)
                    needTeleport = true;
            }
            float* prev = n.lastSnapPos[index];
            bool same = std::abs(prev[0] - want[0]) + std::abs(prev[1] - want[1]) + std::abs(prev[2] - want[2]) < 0.1f;
            if (!needTeleport || now - n.lastSnap[index] < 250 || (same && n.snapRepeats[index] >= 3))
                continue;
            n.lastSnap[index] = now;
            n.snapRepeats[index] = same ? n.snapRepeats[index] + 1 : 1;
            memcpy(prev, want, sizeof(want));
            float snapY = want[1] + (eitherAirborne ? 0.0f : 0.08f);
            bool moved = ridingTitan
                             ? TeleportPhysics(ctx, base, FindPhysics(n, ridingTitan), want[0], snapY, want[2])
                             : TeleportPlayer(ctx, base, actor, want[0], snapY, want[2]);
            if (moved)
            {
                n.teleports++;
                if (mp::Trace())
                    Log("[mp] P%u%s (slot %u) off by %.2f (h=%.2f y=%.2f air=%d/%d): to its machine's (%.1f, %.1f, %.1f)",
                        index + 1, ridingTitan ? " [titan]" : "", slot + 1, dist3d, horiz, dy,
                        int(ownerAirborne), int(copyAirborne), want[0], snapY, want[2]);
            }
        }
    }

    // The players stay together, as the shared co-op camera kept them, each with its own camera. Game
    // thread: where player 1 is and, past LeashUnits() from the middle of the others, the way away from
    // them (for Leash on the input reads); and its own player further than twice that for 1.5 s (a fall,
    // a hit, a jump) goes back next to the teammate in play with the lowest slot (1.2 apart per slot): its
    // machine moves it, the others follow its position. Not while a cutscene or a video plays.
    void UpdateLocalPlayer(PPCContext& ctx, uint8_t* base, Net& n)
    {
        static uint64_t farSince;
        float leash = LeashUnits(), cx = 0, cz = 0, away[2] = {0, 0}, pos[3] = {};
        if (cutscenes::CutscenePlaying())
            n.quietUntil = NowMs() + CUTSCENE_QUIET_MS;
        bool quiet = NowMs() < n.quietUntil;
        uint32_t ridingTitan = mp::PlayerOnFoot(0) && !mp::HitpointsHeld(0) && !quiet ? JackedTitanOfPlayer(n, 0) : 0;
        uint32_t actor = ridingTitan ? ridingTitan : (mp::PlayerOnFoot(0) && !mp::HitpointsHeld(0) && !quiet ? PlayerActor(0) : 0);
        uint32_t xf = actor ? LoadBE32(actor + 44) : 0;
        bool inPlay = GuestPointer(xf);
        float distance = 0;
        if (inPlay)
        {
            pos[0] = LoadF(xf + 48), pos[1] = LoadF(xf + 52), pos[2] = LoadF(xf + 56);
            if (leash > 0 && OthersCentre(n, 0, cx, cz))
            {
                float dx = pos[0] - cx, dz = pos[2] - cz;
                distance = std::sqrt(dx * dx + dz * dz);
                if (distance > leash)
                    away[0] = dx / distance, away[1] = dz / distance;
            }
        }
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            memcpy(n.myPos, pos, sizeof(pos));
            n.myInPlay = inPlay;
            n.myRiding = ridingTitan != 0;
            n.awayX = away[0], n.awayZ = away[1];
        }
        uint64_t now = NowMs();
        if (!inPlay || distance <= 2 * leash || cutscenes::CutscenePlaying())
        {
            farSince = 0;
            return;
        }
        if (!farSince)
            farSince = now;
        if (now - farSince < 1500)
            return;
        farSince = 0;
        uint32_t target = MAX_PLAYERS;
        for (uint32_t j = 1; j < n.players && j < MAX_PLAYERS; ++j)
            if (mp::PlayerOnFoot(j) && !mp::HitpointsHeld(j) && (target == MAX_PLAYERS || SlotOf(n.slot, j) < SlotOf(n.slot, target)))
                target = j;
        uint32_t targetActor = target < MAX_PLAYERS ? PlayerActor(target) : 0, txf = targetActor ? LoadBE32(targetActor + 44) : 0;
        if (!GuestPointer(txf))
            return;
        float x = LoadF(txf + 48) + 1.2f * (n.slot + 1), y = LoadF(txf + 52) + 0.5f, z = LoadF(txf + 56) - 1.5f;
        bool moved = mp::TeleportCrash(ctx, base, mp::PlayerCrash(0), x, y, z);
        Log("[mp] too far from the others (%.1f): back next to slot %u at (%.1f, %.1f, %.1f)%s", distance, SlotOf(n.slot, target) + 1,
            x, y, z, moved ? "" : ", not moved");
    }

    // The input reads: past the leash, the part of player 1's stick that walks further away from the others
    // is taken out (walking back or along stays). The other machines get the pad as it is here, so they
    // see the same moves.
    void Leash(Net& n, XINPUT_GAMEPAD& pad)
    {
        float ax, az, fx, fz;
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            ax = n.awayX, az = n.awayZ;
        }
        if ((!ax && !az) || !(pad.sThumbLX || pad.sThumbLY) || !CameraForward(fx, fz))
            return;
        float sx = pad.sThumbLX, sy = pad.sThumbLY;
        float wx = sx * fz + sy * fx, wz = -sx * fx + sy * fz;  // stick.x * right + stick.y * forward
        float out = wx * ax + wz * az;
        if (out <= 0)
            return;
        wx -= out * ax, wz -= out * az;
        pad.sThumbLX = int16_t(std::clamp(wx * fz - wz * fx, -32768.0f, 32767.0f));  // back onto the camera's axes
        pad.sThumbLY = int16_t(std::clamp(wx * fx + wz * fz, -32768.0f, 32767.0f));
    }

    void LocalPad(void* padBytes, bool poll)
    {
        if (!Enabled())
            return;
        Net& n = N();
        // Only in a level: in the menus the host's title screen would take it as player 1.
        if (n.role == Role::None || !InLevel())
            return;
        Leash(n, *static_cast<XINPUT_GAMEPAD*>(padBytes));
        // The peer runs this player on the same pad; pause stays local (no START / BACK).
        XINPUT_GAMEPAD pad = *static_cast<const XINPUT_GAMEPAD*>(padBytes);
        pad.wButtons &= ~(0x0010 | 0x0020);
        if (!poll)
            return;
        uint64_t now = NowMs();
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            n.pollEpoch++;
        }
        float forward[2] = {0, 0};
        CameraForward(forward[0], forward[1]);
        // Read live local actor position & CPhysicsBehaviour airborne state on the game thread so the
        // packet never ships Frame N-1's stale myPos alongside Frame N's jump button.
        float where[3] = {};
        bool inPlay = false, riding = false, airborne = false;
        bool quiet = cutscenes::CutscenePlaying() || now < n.quietUntil;
        if (!quiet && mp::PlayerOnFoot(0) && !mp::HitpointsHeld(0))
        {
            uint32_t ridingTitan = JackedTitanOfPlayer(n, 0);
            uint32_t actor = ridingTitan ? ridingTitan : PlayerActor(0);
            uint32_t xf = actor ? LoadBE32(actor + 44) : 0;
            if (GuestPointer(xf))
            {
                where[0] = LoadF(xf + 48);
                where[1] = LoadF(xf + 52);
                where[2] = LoadF(xf + 56);
                inPlay = true;
                riding = ridingTitan != 0;
                airborne = PhysicsAirborne(ActivePlayerPhysics(n, 0));
            }
        }
        else
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            memcpy(where, n.myPos, sizeof(where));
            inPlay = n.myInPlay && !quiet;
            riding = n.myRiding;
        }
        uint64_t elapsed = now - n.lastPadSend;
        bool buttonsChanged = pad.wButtons != n.lastSentPad.wButtons ||
                              (pad.bLeftTrigger >= 30) != (n.lastSentPad.bLeftTrigger >= 30) ||
                              (pad.bRightTrigger >= 30) != (n.lastSentPad.bRightTrigger >= 30);
        if (buttonsChanged)
        {
            uint16_t serial = ++n.sentBtnSerial;
            n.sentBtnRing[serial & 7] = { serial, uint32_t(now), pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger };
            if (n.sentBtnCount < 8)
                n.sentBtnCount++;
            n.padBurstLeft = 2;  // re-send the new edge log on the next 2 polls for UDP loss resilience
        }
        bool padChanged = buttonsChanged || memcmp(&pad, &n.lastSentPad, sizeof(pad)) != 0;
        bool stickActive = pad.sThumbLX != 0 || pad.sThumbLY != 0;
        bool camChanged = std::abs(forward[0] - n.lastSentForward[0]) + std::abs(forward[1] - n.lastSentForward[1]) > 0.002f;
        bool posChanged = std::abs(where[0] - n.lastSentPos[0]) + std::abs(where[1] - n.lastSentPos[1]) +
                          std::abs(where[2] - n.lastSentPos[2]) > 0.01f;
        // Send button/trigger edges immediately (+ 2-poll burst); while moving, airborne, or rotating
        // camera send every frame up to ~60 Hz (14 ms min); when completely idle keep the 50 ms heartbeat.
        bool shouldSend = false;
        if (buttonsChanged)
            shouldSend = true;
        else if (n.padBurstLeft > 0)
        {
            shouldSend = true;
            n.padBurstLeft--;
        }
        else if (padChanged)
            shouldSend = elapsed >= 8;
        else if (stickActive || camChanged || posChanged || airborne)
            shouldSend = elapsed >= 14;
        else
            shouldSend = elapsed >= 50;
        if (!shouldSend)
            return;
        if (Trace() && pad.wButtons != n.lastSentPad.wButtons)
            Log("[mp] pad out t=%llu buttons %04X", (unsigned long long)now, pad.wButtons);
        n.lastSentPad = pad;
        n.lastSentForward[0] = forward[0];
        n.lastSentForward[1] = forward[1];
        memcpy(n.lastSentPos, where, sizeof(where));
        n.lastPadSend = now;
        std::vector<uint8_t> packet;
        packet.reserve(PAD_PACKET_V2);
        Put32(packet, INPUT_MAGIC);
        Put32(packet, n.slot);
        Put32(packet, uint32_t(++n.sentPadSequence));
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(&pad);
        packet.insert(packet.end(), raw, raw + sizeof(pad));
        for (float f : {forward[0], forward[1], where[0], where[1], where[2]})
        {
            uint32_t bits;
            memcpy(&bits, &f, 4);
            Put32(packet, bits);
        }
        Put32(packet, (inPlay ? 1u : 0u) | (riding ? 2u : 0u) | (airborne ? 4u : 0u));
        // Backwards-compatible V2 tail (32 bytes): sender timestamp, airborne bit, and 4 newest button edges.
        uint32_t sendMs = uint32_t(now);
        Put32(packet, sendMs);
        uint8_t logCount = uint8_t(std::min<uint32_t>(n.sentBtnCount, 4));
        packet.push_back(logCount);
        packet.push_back(airborne ? 1u : 0u);
        Put16(packet, n.sentBtnSerial);
        for (int i = 0; i < 4; ++i)
        {
            if (i < int(logCount))
            {
                const Net::SentBtnChange& c = n.sentBtnRing[(n.sentBtnSerial - uint16_t(i)) & 7];
                uint32_t ago = sendMs - c.ms;
                Put16(packet, uint16_t(std::min<uint32_t>(ago, 65535u)));
                Put16(packet, c.buttons);
                packet.push_back(c.lt);
                packet.push_back(c.rt);
            }
            else
            {
                Put16(packet, 0);
                Put16(packet, 0);
                packet.push_back(0);
                packet.push_back(0);
            }
        }
        SendToPeers(n, packet.data(), packet.size());
    }

    // Gentle world-stick guidance for a remote player's copy (x, z; full = 32767). Behind-lag at full speed
    // is closed cleanly by SoftNudgePhysics; Steer handles lateral alignment, ahead slow-down, and grounded
    // idle catch-up without disturbing vertical jumps or shrinking square-diagonal sticks. padMutex held.
    bool Steer(Net& n, uint32_t slot, uint32_t index, bool moving, float ownerWx, float ownerWz, float out[2])
    {
        uint64_t now = NowMs();
        uint64_t at = n.remotePosAt[slot];
        if (!n.remoteInPlay[slot] || !at || now - at > 1000 || now - n.lastSnap[index] < 100 || !mp::PlayerOnFoot(index) ||
            mp::HitpointsHeld(index) || cutscenes::CutscenePlaying() || now < n.quietUntil)
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        uint32_t ridingTitan = JackedTitanOfPlayer(n, index);
        if (n.remoteRiding[slot] != (ridingTitan != 0))
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        uint32_t actor = ridingTitan ? ridingTitan : PlayerActor(index), xf = actor ? LoadBE32(actor + 44) : 0;
        if (!GuestPointer(xf))
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        bool airborne = n.remoteAirborne[slot] || PhysicsAirborne(ActivePlayerPhysics(n, index));
        float tx = n.remotePos[slot][0], tz = n.remotePos[slot][2];
        if (moving || airborne)
        {
            float age = std::clamp(float(now > at ? now - at : 0) * 0.001f, 0.0f, 0.10f);
            tx += n.remoteVel[slot][0] * age;
            tz += n.remoteVel[slot][2] * age;
        }
        float dx = tx - LoadF(xf + 48), dz = tz - LoadF(xf + 56);
        float d = std::sqrt(dx * dx + dz * dz);
        if (d > TELEPORT_PAST)
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        if (moving)
        {
            n.remoteIdleSteer[slot] = false;
            float wlen = std::sqrt(ownerWx * ownerWx + ownerWz * ownerWz);
            if (!(wlen > 1.0f))
                return false;
            float ux = ownerWx / wlen, uz = ownerWz / wlen;     // forward unit vector of owner's stick
            float px = -uz, pz = ux;                            // lateral unit vector
            float along = dx * ux + dz * uz;                    // >0 = copy behind owner, <0 = copy ahead
            float lat = dx * px + dz * pz;
            float corrAlong = 0.0f, corrLat = 0.0f;
            if (airborne)
            {
                // Airborne: gentle lateral alignment only; never brake forward jump speed.
                if (std::abs(lat) > 0.75f)
                    corrLat = (lat > 0 ? 1.0f : -1.0f) * std::clamp((std::abs(lat) - 0.75f) / 2.0f, 0.0f, 1.0f) * 0.30f * 32767.0f;
            }
            else
            {
                if (std::abs(lat) > 0.50f)
                    corrLat = (lat > 0 ? 1.0f : -1.0f) * std::clamp((std::abs(lat) - 0.50f) / 1.8f, 0.0f, 1.0f) * 0.45f * 32767.0f;
                // Only trim speed if copy is ahead of owner; behind-lag is closed by SoftNudgePhysics.
                if (along < -MOVE_STEER_FROM)
                    corrAlong = -std::clamp((-along - MOVE_STEER_FROM) / 2.0f, 0.0f, 1.0f) * 0.40f * 32767.0f;
            }
            if (corrAlong == 0.0f && corrLat == 0.0f)
                return false;
            out[0] = ux * corrAlong + px * corrLat;
            out[1] = uz * corrAlong + pz * corrLat;
            return true;
        }
        // Idle: never push a straight-up jump sideways in mid-air.
        if (airborne)
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        if (!n.remoteIdleSteer[slot])
        {
            if (d <= IDLE_STEER_START)
                return false;
            n.remoteIdleSteer[slot] = true;
        }
        else if (d <= IDLE_STEER_STOP)
        {
            n.remoteIdleSteer[slot] = false;
            return false;
        }
        float speed = std::clamp((d - 0.10f) / 1.5f, 0.28f, 1.0f) * 32767.0f;
        out[0] = dx / d * speed, out[1] = dz / d * speed;
        return true;
    }

    bool RemotePad(uint32_t user, void* pad, bool poll)
    {
        if (!Enabled())
            return false;
        Net& n = N();
        // Players 2-8 are shown on foot at the start (mp_players.cpp): controller `user` stays plugged in,
        // on the pad of the slot it plays; a player that went quiet leaves its Crash standing.
        if (n.role == Role::None || user == 0 || user >= n.players || !InLevel())
            return false;
        // Drain waiting network packets right before polling so remote jumps/inputs arrive 1 frame earlier.
        if (poll)
            DrainNetwork(n);
        uint32_t slot = SlotOf(n.slot, user);
        XINPUT_GAMEPAD& game = *static_cast<XINPUT_GAMEPAD*>(pad);
        game = {};
        // A menu over the level here (this machine's pause, a tutorial): the frontend takes any controller's
        // buttons, so the remote players' stay off it (their Crashes stand until it closes).
        if (input::pc::InMenus())
            return true;
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            uint64_t now = NowMs();
            bool fresh = n.remotePadAt[slot] && now - n.remotePadAt[slot] <= 2000;
            if (fresh)
            {
                memcpy(pad, &n.remotePad[slot], sizeof(XINPUT_GAMEPAD));
                if (poll && n.remoteBtnConsumedEpoch[slot] != n.pollEpoch)
                {
                    n.remoteBtnConsumedEpoch[slot] = n.pollEpoch;
                    if (!n.remoteBtnQueue[slot].empty())
                    {
                        const Net::BtnEvent& next = n.remoteBtnQueue[slot].front();
                        uint32_t wantHold = next.senderMs - n.remoteBtnShown[slot].senderMs;
                        if (wantHold > 500)
                            wantHold = 0;
                        uint64_t heldFor = n.remoteBtnShownAt[slot] && now >= n.remoteBtnShownAt[slot] ? now - n.remoteBtnShownAt[slot] : 9999;
                        if (n.remoteBtnQueue[slot].size() >= 3 || wantHold <= 8 || heldFor + 8 >= wantHold)
                        {
                            n.remoteBtnShown[slot] = next;
                            n.remoteBtnShownAt[slot] = now;
                            n.remoteBtnQueue[slot].pop_front();
                        }
                    }
                    else
                    {
                        n.remoteBtnShown[slot].buttons = n.remotePad[slot].wButtons;
                        n.remoteBtnShown[slot].lt = n.remotePad[slot].bLeftTrigger;
                        n.remoteBtnShown[slot].rt = n.remotePad[slot].bRightTrigger;
                    }
                }
                game.wButtons = n.remoteBtnShown[slot].buttons;
                game.bLeftTrigger = n.remoteBtnShown[slot].lt;
                game.bRightTrigger = n.remoteBtnShown[slot].rt;
            }
            // The left stick as the sender meant it in the world: from its camera's axes to this one's.
            float fx = n.remoteForward[slot][0], fz = n.remoteForward[slot][1], gx = 0, gz = 0;
            bool camera = CameraForward(gx, gz);
            float wx = 0, wz = 0;
            if ((fx || fz) && camera && (game.sThumbLX || game.sThumbLY))
            {
                float sx = game.sThumbLX, sy = game.sThumbLY;
                wx = sx * fz + sy * fx, wz = -sx * fx + sy * fz;  // stick.x * right + stick.y * forward
            }
            // Off from where its machine has it: gentle steer without shrinking square-diagonal sticks.
            bool moving = wx != 0.0f || wz != 0.0f;
            float steer[2];
            bool steering = camera && Steer(n, slot, user, moving, wx, wz, steer);
            if (steering)
            {
                wx = moving ? wx + steer[0] : steer[0];
                wz = moving ? wz + steer[1] : steer[1];
            }
            if (wx || wz)
            {
                float sx = game.sThumbLX, sy = game.sThumbLY;
                float rx = wx * gz - wz * gx, ry = wx * gx + wz * gz;   // onto this camera's right / forward
                // Square-preserving uniform scale: preserves exact movement angle (no 8 deg per-axis clamp bend)
                // and keeps full square/WASD diagonal speed instead of circular-clamping down by 30%.
                float maxAxis = std::max(std::abs(rx), std::abs(ry));
                if (maxAxis > 32767.0f)
                {
                    float scale = 32767.0f / maxAxis;
                    rx *= scale;
                    ry *= scale;
                }
                game.sThumbLX = int16_t(std::clamp(rx, -32768.0f, 32767.0f));
                game.sThumbLY = int16_t(std::clamp(ry, -32768.0f, 32767.0f));
                static uint64_t traced[MAX_PLAYERS];
                if (Trace() && NowMs() - traced[slot] >= 400)
                {
                    traced[slot] = NowMs();
                    Log("[mp] stick slot %u: (%.0f, %.0f) camera (%.2f, %.2f) -> (%d, %d) camera (%.2f, %.2f)", slot + 1, sx, sy,
                        fx, fz, game.sThumbLX, game.sThumbLY, gx, gz);
                }
            }
        }
        return true;
    }

    // The gameplay camera frames the actors with a registered CCameraInterestBehaviour (vtable 0x8200DB6C;
    // vf11 = SetEnabled -> sub_820E10E8 adds it to the CCameraManager, manager 4, with sub_821B2830 and
    // removes it with sub_821B2950; +0x3C bit 0x40 = registered, +0x38 its id). Every Crash is one, so all
    // machines framed the whole group the same way, as the shared co-op camera does. Online each machine has
    // its own screen: the remote players' interests are taken out (again after a show turns them back on).
    void LocalCamera(PPCContext& ctx, uint8_t* base, Net& n)
    {
        constexpr uint32_t INTEREST_VTABLE = 0x8200DB6C;
        uint32_t cameras = LoadBE32(0x824A7A24 + 28 + 4 * 4);
        if (!GuestPointer(cameras))
            return;
        auto stripInterest = [&](uint32_t actor, uint32_t& interest, uint32_t i, bool titan) {
            uint32_t controller = actor ? LoadBE32(actor + 0x1C) : 0;
            if (!GuestPointer(controller))
                return;
            if (!GuestPointer(interest) || LoadBE32(interest) != INTEREST_VTABLE || LoadBE32(interest + BEHAVIOUR_ACTOR) != actor)
            {
                interest = 0;
                for (uint32_t o = 0; o < 0x400 && !interest; o += 4)
                    if (uint32_t b = LoadBE32(controller + o); GuestPointer(b) && LoadBE32(b) == INTEREST_VTABLE &&
                                                              LoadBE32(b + BEHAVIOUR_ACTOR) == actor)
                        interest = b;
                if (!interest)
                    return;
            }
            uint8_t* flags = g_memory.Translate(interest + 0x3C);
            if (!(*flags & 0x40))
                return;
            PPCContext call = ctx;
            call.r3.u64 = cameras;
            call.r4.u64 = LoadBE32(interest + 0x38);
            call.r5.u64 = actor;
            call.r6.u64 = interest;
            sub_821B2950(call, base);
            *flags &= ~0x40;
            if (mp::Trace())
                Log("[mp] camera: player %u%s no longer framed here", i + 1, titan ? " (titan)" : "");
        };
        for (uint32_t i = 1; i < MAX_PLAYERS; ++i)
        {
            stripInterest(PlayerActor(i), n.interests[i], i, false);
            if (uint32_t titan = JackedTitanOfPlayer(n, i))
                stripInterest(titan, n.titanInterests[i], i, true);
        }
    }

    // A new level: nothing of the last one's actors, players or corrections is kept.
    void NewLevel(Net& n)
    {
        n.sent.clear();
        n.latest.clear();
        n.local.clear();
        n.damageables.clear();
        n.physics.clear();
        n.jackings.clear();
        n.origNames.clear();
        n.jackEvents.clear();
        n.lastStunSent.clear();
        for (auto& d : n.jacksDone)
            d.clear();
        n.characterSnapAt.clear();
        n.lastSequence = 0;
        memset(n.lookDone, 0, sizeof(n.lookDone));
        memset(n.interests, 0, sizeof(n.interests));
        memset(n.titanInterests, 0, sizeof(n.titanInterests));
        {
            std::lock_guard<std::mutex> lock(n.padMutex);
            memset(n.remoteVel, 0, sizeof(n.remoteVel));
            memset(n.remoteIdleSteer, 0, sizeof(n.remoteIdleSteer));
            memset(n.remoteRiding, 0, sizeof(n.remoteRiding));
            memset(n.remoteAirborne, 0, sizeof(n.remoteAirborne));
            memset(n.remoteGroundedSince, 0, sizeof(n.remoteGroundedSince));
            memset(n.remoteSendMs, 0, sizeof(n.remoteSendMs));
            memset(n.haveRemoteSendMs, 0, sizeof(n.haveRemoteSendMs));
            memset(n.remoteBtnSerial, 0, sizeof(n.remoteBtnSerial));
            memset(n.haveBtnSerial, 0, sizeof(n.haveBtnSerial));
            memset(n.remoteBtnShown, 0, sizeof(n.remoteBtnShown));
            memset(n.remoteBtnShownAt, 0, sizeof(n.remoteBtnShownAt));
            memset(n.remoteBtnConsumedEpoch, 0, sizeof(n.remoteBtnConsumedEpoch));
            for (auto& q : n.remoteBtnQueue)
                q.clear();
            memset(n.remoteNotRidingSince, 0, sizeof(n.remoteNotRidingSince));
        }
        memset(n.sentBtnRing, 0, sizeof(n.sentBtnRing));
        n.sentBtnCount = 0;
        n.sentBtnSerial = 0;
        n.padBurstLeft = 0;
        n.lastCorrectAt = 0;
        n.nudges = 0;
        memset(n.lastSentForward, 0, sizeof(n.lastSentForward));
        memset(n.lastSentPos, 0, sizeof(n.lastSentPos));
        memset(n.lastSnap, 0, sizeof(n.lastSnap));
        memset(n.snapRepeats, 0, sizeof(n.snapRepeats));
        Log("[mp] net: level up as %s, player %u of %u", n.role == Role::Host ? "host" : "client", n.slot + 1, n.players);
    }

    void LevelLoaded(PPCContext& ctx, uint8_t* base)
    {
        g_levelSerial++;
        static bool wasScaling = false;
        if (!Enabled() && !wasScaling)
            return;
        Net& n = N();
        n.coopSpawnNames.clear();
        n.coopActors.clear();
        n.coopDeaths.clear();
        for (auto& ready : n.coopReady)
            ready.clear();
        bool scaling = Enabled() && ScalingFor(n);
        if (scaling || wasScaling)
            InstallCoopSpawns(ctx, base, n);
        wasScaling = scaling;
    }

    void NetTick(PPCContext& ctx, uint8_t* base)
    {
        Net& n = N();
        bool inLevel = InLevel();
        if (inLevel != n.wasInLevel)
        {
            n.wasInLevel = inLevel;
            if (inLevel && n.role != Role::None)
                NewLevel(n);
        }
        // Drain incoming packets BEFORE CorrectRemotePlayers so corrections use this frame's remotePos.
        DrainNetwork(n);
        if (n.role != Role::None && inLevel)
        {
            FixLooks(ctx, base, n, n.players);
            LocalCamera(ctx, base, n);
            DepartedPlayers(ctx, base, n);
            UpdateLocalPlayer(ctx, base, n);
            CorrectRemotePlayers(ctx, base, n);
        }
        else if (inLevel && mp::Players() > 2)
            FixLooks(ctx, base, n, mp::Players());
        if (n.role == Role::Host)
            HostTick(ctx, base, n);
        else if (n.role == Role::Client)
            ApplyJacks(ctx, base, n);
    }
}

// CActorManager::vf10: the actors' update; on a client the host's transforms go in right after it.
PPC_FUNC(sub_82092668)
{
    // Collision still runs during the load barrier; the actor tick must process its trigger queues.
    __imp__sub_82092668(ctx, base);
    if (mp::Enabled() && N().role == Role::Client && !mp::menu::HoldingWorld())
        ClientApply(ctx, base, N());
}

// CAIManager::vf10 / CObjectiveManager::vf10: skipped on a client with CRASH_MP_SUPPRESS, once its
// level is up (player 1 spawned by the level's own objectives, the host already sending).
static bool ClientSuppresses(bool what)
{
    return what && mp::Enabled() && N().role == Role::Client && !N().latest.empty() && !mp::PlayerActors().empty();
}

PPC_FUNC(sub_82099058)
{
    if (mp::Online() && mp::menu::HoldingWorld())
        return;
    if (ClientSuppresses(N().suppressAi))
        return;
    __imp__sub_82099058(ctx, base);
}

PPC_FUNC(sub_8220AC38)
{
    if (mp::Online() && mp::menu::HoldingWorld())
        return;
    if (ClientSuppresses(N().suppressObjectives))
        return;
    if (mp::Online())
        SpawnNames(ctx, base);
    __imp__sub_8220AC38(ctx, base);
}

PPC_FUNC(sub_82210E78)
{
    uint32_t action = ctx.r3.u32, name = ctx.r5.u32;
    bool extra = mp::Online() && GuestPointer(name) &&
                 !strncmp(reinterpret_cast<const char*>(g_memory.Translate(name)), "mp_coop_fodder_", 15);
    __imp__sub_82210E78(ctx, base);
    if (extra)
        N().coopSpawnNames.insert((uint64_t(LoadBE32(action + 52)) << 32) | LoadBE32(action + 56));
}

PPC_FUNC(sub_82210F80)
{
    uint32_t action = ctx.r3.u32;
    if (!mp::Online() || !N().coopSpawnNames.count((uint64_t(LoadBE32(action + 52)) << 32) | LoadBE32(action + 56)))
    {
        __imp__sub_82210F80(ctx, base);
        return;
    }
    // Point the native spawn at a nearby position using the same locator, room and orientation.
    PPCContext lookup = ctx;
    lookup.r3.u64 = action + 60;
    sub_82260720(lookup, base);
    uint32_t locator = lookup.r3.u32;
    float x = 0;
    if (GuestPointer(locator))
    {
        x = LoadF(locator + 152);
        StoreF(locator + 152, x + 0.75f);
    }
    __imp__sub_82210F80(ctx, base);
    if (GuestPointer(locator))
        StoreF(locator + 152, x);
    uint32_t actor = LoadBE32(action + 12);
    if (ControllerType(actor) != 0x82017D5C)
        return;
    uint64_t id = NameOf(actor);
    Net& n = N();
    n.coopActors.insert(id);
    n.coopDeaths.erase(id);
    if (mp::Trace())
        Log("[mp] co-op fodder %08X:%08X spawned (locator offset %.2f)", uint32_t(id >> 32), uint32_t(id),
            GuestPointer(locator) ? 0.75 : 0.0);
}

// CJackingBehaviour::StartJacking(this, titanActor): preserve the titan's original pre-jack network ID
// (sub_82120670 overwrites actor + 8 with a generic "JackedCharacterN" hash) and broadcast JACK_START when
// this machine's local player mounts a titan.
PPC_FUNC(sub_82120C08)
{
    uint32_t beh = ctx.r3.u32;
    uint32_t titan = ctx.r4.u32;
    Net& n = N();
    uint32_t crashActor = GuestPointer(beh) ? LoadBE32(beh + BEHAVIOUR_ACTOR) : 0;
    if (GuestPointer(crashActor))
        n.jackings[crashActor] = beh;
    uint64_t origTitanName = GuestPointer(titan) ? NameOf(titan) : 0;
    __imp__sub_82120C08(ctx, base);
    if (!mp::Enabled() || !GuestPointer(titan))
        return;
    uint64_t newRaw = RawNameOf(titan);
    if (origTitanName && newRaw != origTitanName)
        n.origNames[titan] = { origTitanName, newRaw };
    if (n.role == Role::None || n.applyingJack || !GuestPointer(beh))
        return;
    uint32_t pJacked = LoadBE32(beh + 36);
    uint32_t mounted = GuestPointer(pJacked) ? LoadBE32(pJacked) : 0;
    if (mounted == titan && crashActor == PlayerActor(0) && origTitanName)
    {
        SendJack(n, JACK_START, origTitanName);
        Log("[mp] %s: local player jacked titan %08X (raw %08X) -> broadcast",
            n.role == Role::Host ? "host" : "client", uint32_t(origTitanName), uint32_t(newRaw));
    }
}

// CJackingBehaviour::EndJacking(this, jacker, jacked, sendMsg): broadcast JACK_END when this machine's
// local player dismounts a titan.
PPC_FUNC(sub_82120D40)
{
    uint32_t beh = ctx.r3.u32;
    Net& n = N();
    uint32_t behActor = GuestPointer(beh) ? LoadBE32(beh + BEHAVIOUR_ACTOR) : 0;
    uint32_t pJacked = GuestPointer(beh) ? LoadBE32(beh + 36) : 0;
    uint32_t wasTitan = GuestPointer(pJacked) ? LoadBE32(pJacked) : 0;
    uint64_t titanName = GuestPointer(wasTitan) ? NameOf(wasTitan) : 0;
    __imp__sub_82120D40(ctx, base);
    if (!mp::Enabled() || n.role == Role::None || n.applyingJack || !wasTitan || !titanName)
        return;
    uint32_t nowTitan = GuestPointer(pJacked) ? LoadBE32(pJacked) : 0;
    if (!nowTitan && behActor == PlayerActor(0))
    {
        SendJack(n, JACK_END, titanName);
        Log("[mp] %s: local player dismounted titan %08X -> broadcast",
            n.role == Role::Host ? "host" : "client", uint32_t(titanName));
    }
}

// IsMoveUnlocked(moveId): on an online client inside the host's level, reflect the host's unlocked
// moves/upgrades (synced in ROSTER) in memory only so the client's local save is never altered.
PPC_FUNC(sub_822161A8)
{
    if (mp::Online() && mp::lobby::IsClient() && mp::InLevel())
    {
        uint32_t mask = mp::lobby::HostMovesMask();
        if (mask && ctx.r3.u32 < 32)
        {
            ctx.r3.u64 = (mask >> ctx.r3.u32) & 1u;
            return;
        }
    }
    __imp__sub_822161A8(ctx, base);
}

// CCharacterObject::~CCharacterObject (r3 = the drawable): its own jacked palette back before it
// releases its palettes (ReplacedPalettes).
PPC_FUNC(sub_822210E0)
{
    uint32_t drawable = ctx.r3.u32;
    auto& replaced = ReplacedPalettes();
    if (auto it = replaced.find(drawable); it != replaced.end())
    {
        StoreBE32(it->second.first, it->second.second);
        replaced.erase(it);
    }
    mp::colors::Forget(drawable);
    __imp__sub_822210E0(ctx, base);
}

namespace mp::net
{
    bool Open(int port)
    {
        Net& n = N();
        if (n.sock != INVALID_SOCKET)
            return true;
        if (!OpenSocket(n, port))
            return false;
        Log("[mp] net: UDP socket on port %d", n.localPort);
        return true;
    }

    void Close()
    {
        Net& n = N();
        if (n.sock == INVALID_SOCKET)
            return;
        n.ioRun = false;
        if (n.io.joinable())
            n.io.join();
        CloseSocket(n.sock);
        n.sock = INVALID_SOCKET;
        n.role = ::Role::None;
        {
            std::lock_guard<std::mutex> lock(n.queueMutex);
            n.queue.clear();
        }
        Log("[mp] net: socket closed");
    }

    bool IsOpen() { return N().sock != INVALID_SOCKET; }
    int LocalPort() { return N().localPort; }

    void SetCoopScaling(bool enabled) { N().coopScaling.store(enabled, std::memory_order_relaxed); }

    void SetRole(Role role, uint32_t slot, uint32_t players, uint32_t hostIp, int hostPort)
    {
        Net& n = N();
        std::lock_guard<std::mutex> lock(n.padMutex);
        ::Role was = n.role;
        n.role = role == Role::Host ? ::Role::Host : role == Role::Client ? ::Role::Client : ::Role::None;
        bool changed = was != n.role || n.slot != slot || n.players != players;
        n.slot = slot;
        n.players = std::clamp<uint32_t>(players, 1, MAX_PLAYERS);
        if (n.role != ::Role::Host)
            memset(n.lobbyClient, 0, sizeof(n.lobbyClient));
        if (role == Role::Client)
        {
            n.peer = {};
            n.peer.sin_family = AF_INET;
            n.peer.sin_addr.s_addr = htonl(hostIp);
            n.peer.sin_port = htons(uint16_t(hostPort));
        }
        if (changed)
            Log("[mp] net: %s, player %u of %u", n.role == ::Role::Host ? "host" : n.role == ::Role::Client ? "client" : "no role",
                slot + 1, n.players);
    }

    void SetClientAddress(uint32_t slot, uint32_t ip, int port)
    {
        Net& n = N();
        if (slot == 0 || slot >= MAX_PLAYERS)
            return;
        std::lock_guard<std::mutex> lock(n.padMutex);
        n.clients[slot] = {};
        n.clients[slot].sin_family = AF_INET;
        n.clients[slot].sin_addr.s_addr = htonl(ip);
        n.clients[slot].sin_port = htons(uint16_t(port));
        n.lobbyClient[slot] = true;
    }

    void SendRaw(uint32_t ip, int port, const void* data, size_t size)
    {
        Net& n = N();
        if (n.sock == INVALID_SOCKET)
            return;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(ip);
        to.sin_port = htons(uint16_t(port));
        sendto(n.sock, static_cast<const char*>(data), int(size), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }

    void SendTo(uint32_t ip, int port, const void* data, size_t size)
    {
        if (mp::eos::IsVirtual(ip))
        {
            mp::eos::SendToVirtual(ip, data, size);
            return;
        }
        if (mp::relay::IsVirtual(ip))
        {
            mp::relay::SendToVirtual(ip, data, size);
            return;
        }
        SendRaw(ip, port, data, size);
    }

    void Broadcast(int port, const void* data, size_t size)
    {
        SendTo(0xFFFFFFFFu, port, data, size);
    }
}
