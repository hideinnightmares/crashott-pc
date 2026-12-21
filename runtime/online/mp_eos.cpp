// Epic Online Services (EOS) P2P & Lobby transport (mp_eos.h).

#include "mp_eos.h"
#include "mp.h"
#include "mp_lobby.h"
#include "mp_relay.h"
#include "../diagnostics.h"
#include "../paths.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef CRASH_HAVE_EOS_LOCAL_CONFIG
#include "eos_local.h"
#endif

#ifdef CRASH_HAVE_EOS
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <eos_sdk.h>
#include <eos_auth.h>
#include <eos_connect.h>
#include <eos_init.h>
#include <eos_lobby.h>
#include <eos_logging.h>
#include <eos_p2p.h>
#endif

namespace mp::eos
{
    namespace
    {
#ifdef CRASH_HAVE_EOS
        struct Config
        {
            std::string productId;
            std::string sandboxId;
            std::string deploymentId;
            std::string clientId;
            std::string clientSecret;
            std::string relayControl = "allow";  // "allow" | "force" | "no"

            bool Valid() const
            {
                return !productId.empty() && !sandboxId.empty() && !deploymentId.empty() &&
                       !clientId.empty() && !clientSecret.empty();
            }
        };

        std::string Trim(std::string s)
        {
            while (!s.empty() && std::isspace(uint8_t(s.front()))) s.erase(s.begin());
            while (!s.empty() && std::isspace(uint8_t(s.back()))) s.pop_back();
            return s;
        }

        std::string Unquote(std::string s)
        {
            s = Trim(std::move(s));
            if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')))
                return s.substr(1, s.size() - 2);
            return s;
        }

        void ParseTomlFile(const std::filesystem::path& path, Config& cfg)
        {
            std::ifstream in(path);
            if (!in)
                return;
            std::string line, section;
            while (std::getline(in, line))
            {
                if (size_t hash = line.find('#'); hash != std::string::npos)
                    line.resize(hash);
                line = Trim(line);
                if (line.empty())
                    continue;
                if (line.front() == '[' && line.back() == ']')
                {
                    section = Trim(line.substr(1, line.size() - 2));
                    continue;
                }
                if (!section.empty() && section != "eos")
                    continue;
                size_t eq = line.find('=');
                if (eq == std::string::npos)
                    continue;
                std::string key = Trim(line.substr(0, eq));
                std::string val = Unquote(line.substr(eq + 1));
                if (key == "product_id") cfg.productId = val;
                else if (key == "sandbox_id") cfg.sandboxId = val;
                else if (key == "deployment_id") cfg.deploymentId = val;
                else if (key == "client_id") cfg.clientId = val;
                else if (key == "client_secret") cfg.clientSecret = val;
                else if (key == "relay_control") cfg.relayControl = val;
            }
        }

        Config LoadConfig()
        {
            Config cfg;
#ifdef CRASH_HAVE_EOS_LOCAL_CONFIG
            cfg.productId = CRASH_EOS_DEFAULT_PRODUCT_ID;
            cfg.sandboxId = CRASH_EOS_DEFAULT_SANDBOX_ID;
            cfg.deploymentId = CRASH_EOS_DEFAULT_DEPLOYMENT_ID;
            cfg.clientId = CRASH_EOS_DEFAULT_CLIENT_ID;
            cfg.clientSecret = CRASH_EOS_DEFAULT_CLIENT_SECRET;
#endif
            // Look for eos.toml next to the exe, then in userdata, then in project config/ (dev builds).
            std::vector<std::filesystem::path> candidates;
            if (!paths::ExeDir().empty())
            {
                candidates.push_back(paths::ExeDir() / "eos.toml");
                candidates.push_back(paths::ExeDir().parent_path() / "config" / "eos.toml");
            }
            if (!paths::UserData().empty())
                candidates.push_back(paths::UserData() / "eos.toml");
            for (const auto& p : candidates)
            {
                std::error_code ec;
                if (std::filesystem::is_regular_file(p, ec))
                    ParseTomlFile(p, cfg);
            }

            auto envStr = [](const char* name, std::string& dst) {
                if (const char* v = getenv(name); v && *v)
                    dst = v;
            };
            envStr("CRASH_EOS_PRODUCT_ID", cfg.productId);
            envStr("CRASH_EOS_SANDBOX_ID", cfg.sandboxId);
            envStr("CRASH_EOS_DEPLOYMENT_ID", cfg.deploymentId);
            envStr("CRASH_EOS_CLIENT_ID", cfg.clientId);
            envStr("CRASH_EOS_CLIENT_SECRET", cfg.clientSecret);
            envStr("CRASH_EOS_RELAY_CONTROL", cfg.relayControl);
            return cfg;
        }

        bool DisabledByEnv()
        {
            const char* env = getenv("CRASH_EOS");
            return env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false"));
        }

        std::filesystem::path FindDllPath()
        {
#ifdef _WIN32
            constexpr const char* LIB_NAME = "EOSSDK-Win64-Shipping.dll";
#else
            constexpr const char* LIB_NAME = "libEOSSDK-Linux-Shipping.so";
#endif
            std::vector<std::filesystem::path> candidates;
            if (!paths::ExeDir().empty())
            {
                candidates.push_back(paths::ExeDir() / LIB_NAME);
                candidates.push_back(paths::ExeDir().parent_path() / "thirdparty" / "eos" / "Bin" / LIB_NAME);
            }
            candidates.push_back(std::filesystem::path("thirdparty") / "eos" / "Bin" / LIB_NAME);
            candidates.push_back(std::filesystem::path(LIB_NAME));
            for (const auto& p : candidates)
            {
                std::error_code ec;
                if (std::filesystem::is_regular_file(p, ec))
                    return p;
            }
            return {};
        }

        constexpr char ALPHABET[33] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
        constexpr const char* BUCKET_ID = "crashrecomp_v1";
        constexpr const char* SOCKET_NAME = "CRASHOTT";
        constexpr const char* ATTR_ROOM_CODE = "ROOM_CODE";
        constexpr uint64_t CONNECT_TIMEOUT_MS = 15000;

        std::string GenerateRoomCode()
        {
            std::string pref;
            if (const char* env = getenv("CRASH_MP_ROOM"))
                if (relay::NormalizeRoomCode(env, pref))
                    return pref;
            std::mt19937 rng{ std::random_device{}() ^ uint32_t(mp::NowMs()) };
            std::string code(6, 'A');
            for (char& c : code)
                c = ALPHABET[rng() % 32u];
            return code;
        }

        // Dynamic function table loaded from EOSSDK-Win64-Shipping.dll / libEOSSDK-Linux-Shipping.so.
        struct Api
        {
#ifdef _WIN32
            HMODULE lib = nullptr;
#else
            void* lib = nullptr;
#endif
            decltype(&EOS_Initialize) Initialize = nullptr;
            decltype(&EOS_Shutdown) Shutdown = nullptr;
            decltype(&EOS_EResult_ToString) EResult_ToString = nullptr;
            decltype(&EOS_Logging_SetCallback) Logging_SetCallback = nullptr;
            decltype(&EOS_Logging_SetLogLevel) Logging_SetLogLevel = nullptr;
            decltype(&EOS_Platform_Create) Platform_Create = nullptr;
            decltype(&EOS_Platform_Release) Platform_Release = nullptr;
            decltype(&EOS_Platform_Tick) Platform_Tick = nullptr;
            decltype(&EOS_Platform_GetAuthInterface) Platform_GetAuthInterface = nullptr;
            decltype(&EOS_Platform_GetConnectInterface) Platform_GetConnectInterface = nullptr;
            decltype(&EOS_Platform_GetLobbyInterface) Platform_GetLobbyInterface = nullptr;
            decltype(&EOS_Platform_GetP2PInterface) Platform_GetP2PInterface = nullptr;
            decltype(&EOS_ProductUserId_IsValid) ProductUserId_IsValid = nullptr;
            decltype(&EOS_ProductUserId_ToString) ProductUserId_ToString = nullptr;

            decltype(&EOS_Auth_Login) Auth_Login = nullptr;
            decltype(&EOS_Auth_CopyUserAuthToken) Auth_CopyUserAuthToken = nullptr;
            decltype(&EOS_Auth_Token_Release) Auth_Token_Release = nullptr;

            decltype(&EOS_Connect_CreateDeviceId) Connect_CreateDeviceId = nullptr;
            decltype(&EOS_Connect_Login) Connect_Login = nullptr;
            decltype(&EOS_Connect_CreateUser) Connect_CreateUser = nullptr;
            decltype(&EOS_Connect_AddNotifyAuthExpiration) Connect_AddNotifyAuthExpiration = nullptr;

            decltype(&EOS_Lobby_CreateLobby) Lobby_CreateLobby = nullptr;
            decltype(&EOS_Lobby_UpdateLobbyModification) Lobby_UpdateLobbyModification = nullptr;
            decltype(&EOS_LobbyModification_AddAttribute) LobbyModification_AddAttribute = nullptr;
            decltype(&EOS_LobbyModification_Release) LobbyModification_Release = nullptr;
            decltype(&EOS_Lobby_UpdateLobby) Lobby_UpdateLobby = nullptr;
            decltype(&EOS_Lobby_DestroyLobby) Lobby_DestroyLobby = nullptr;
            decltype(&EOS_Lobby_LeaveLobby) Lobby_LeaveLobby = nullptr;
            decltype(&EOS_Lobby_CreateLobbySearch) Lobby_CreateLobbySearch = nullptr;
            decltype(&EOS_LobbySearch_SetParameter) LobbySearch_SetParameter = nullptr;
            decltype(&EOS_LobbySearch_Find) LobbySearch_Find = nullptr;
            decltype(&EOS_LobbySearch_GetSearchResultCount) LobbySearch_GetSearchResultCount = nullptr;
            decltype(&EOS_LobbySearch_CopySearchResultByIndex) LobbySearch_CopySearchResultByIndex = nullptr;
            decltype(&EOS_LobbySearch_Release) LobbySearch_Release = nullptr;
            decltype(&EOS_LobbyDetails_GetLobbyOwner) LobbyDetails_GetLobbyOwner = nullptr;
            decltype(&EOS_LobbyDetails_Release) LobbyDetails_Release = nullptr;
            decltype(&EOS_Lobby_JoinLobby) Lobby_JoinLobby = nullptr;

            decltype(&EOS_P2P_SetRelayControl) P2P_SetRelayControl = nullptr;
            decltype(&EOS_P2P_AddNotifyPeerConnectionRequest) P2P_AddNotifyPeerConnectionRequest = nullptr;
            decltype(&EOS_P2P_RemoveNotifyPeerConnectionRequest) P2P_RemoveNotifyPeerConnectionRequest = nullptr;
            decltype(&EOS_P2P_AcceptConnection) P2P_AcceptConnection = nullptr;
            decltype(&EOS_P2P_CloseConnections) P2P_CloseConnections = nullptr;
            decltype(&EOS_P2P_SendPacket) P2P_SendPacket = nullptr;
            decltype(&EOS_P2P_GetNextReceivedPacketSize) P2P_GetNextReceivedPacketSize = nullptr;
            decltype(&EOS_P2P_ReceivePacket) P2P_ReceivePacket = nullptr;

            bool Load(const std::filesystem::path& path)
            {
                if (lib)
                    return true;
#ifdef _WIN32
                lib = LoadLibraryW(path.c_str());
#else
                lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
                if (!lib)
                {
                    Log("[eos] failed to load %s", path.string().c_str());
                    return false;
                }
                bool ok = true;
                auto sym = [&](auto& fn, const char* name) {
#ifdef _WIN32
                    void* p = reinterpret_cast<void*>(GetProcAddress(lib, name));
#else
                    void* p = dlsym(lib, name);
#endif
                    if (!p)
                    {
                        Log("[eos] missing export %s", name);
                        ok = false;
                    }
                    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p);
                };
                sym(Initialize, "EOS_Initialize");
                sym(Shutdown, "EOS_Shutdown");
                sym(EResult_ToString, "EOS_EResult_ToString");
                sym(Logging_SetCallback, "EOS_Logging_SetCallback");
                sym(Logging_SetLogLevel, "EOS_Logging_SetLogLevel");
                sym(Platform_Create, "EOS_Platform_Create");
                sym(Platform_Release, "EOS_Platform_Release");
                sym(Platform_Tick, "EOS_Platform_Tick");
                sym(Platform_GetAuthInterface, "EOS_Platform_GetAuthInterface");
                sym(Platform_GetConnectInterface, "EOS_Platform_GetConnectInterface");
                sym(Platform_GetLobbyInterface, "EOS_Platform_GetLobbyInterface");
                sym(Platform_GetP2PInterface, "EOS_Platform_GetP2PInterface");
                sym(ProductUserId_IsValid, "EOS_ProductUserId_IsValid");
                sym(ProductUserId_ToString, "EOS_ProductUserId_ToString");

                sym(Auth_Login, "EOS_Auth_Login");
                sym(Auth_CopyUserAuthToken, "EOS_Auth_CopyUserAuthToken");
                sym(Auth_Token_Release, "EOS_Auth_Token_Release");

                sym(Connect_CreateDeviceId, "EOS_Connect_CreateDeviceId");
                sym(Connect_Login, "EOS_Connect_Login");
                sym(Connect_CreateUser, "EOS_Connect_CreateUser");
                sym(Connect_AddNotifyAuthExpiration, "EOS_Connect_AddNotifyAuthExpiration");

                sym(Lobby_CreateLobby, "EOS_Lobby_CreateLobby");
                sym(Lobby_UpdateLobbyModification, "EOS_Lobby_UpdateLobbyModification");
                sym(LobbyModification_AddAttribute, "EOS_LobbyModification_AddAttribute");
                sym(LobbyModification_Release, "EOS_LobbyModification_Release");
                sym(Lobby_UpdateLobby, "EOS_Lobby_UpdateLobby");
                sym(Lobby_DestroyLobby, "EOS_Lobby_DestroyLobby");
                sym(Lobby_LeaveLobby, "EOS_Lobby_LeaveLobby");
                sym(Lobby_CreateLobbySearch, "EOS_Lobby_CreateLobbySearch");
                sym(LobbySearch_SetParameter, "EOS_LobbySearch_SetParameter");
                sym(LobbySearch_Find, "EOS_LobbySearch_Find");
                sym(LobbySearch_GetSearchResultCount, "EOS_LobbySearch_GetSearchResultCount");
                sym(LobbySearch_CopySearchResultByIndex, "EOS_LobbySearch_CopySearchResultByIndex");
                sym(LobbySearch_Release, "EOS_LobbySearch_Release");
                sym(LobbyDetails_GetLobbyOwner, "EOS_LobbyDetails_GetLobbyOwner");
                sym(LobbyDetails_Release, "EOS_LobbyDetails_Release");
                sym(Lobby_JoinLobby, "EOS_Lobby_JoinLobby");

                sym(P2P_SetRelayControl, "EOS_P2P_SetRelayControl");
                sym(P2P_AddNotifyPeerConnectionRequest, "EOS_P2P_AddNotifyPeerConnectionRequest");
                sym(P2P_RemoveNotifyPeerConnectionRequest, "EOS_P2P_RemoveNotifyPeerConnectionRequest");
                sym(P2P_AcceptConnection, "EOS_P2P_AcceptConnection");
                sym(P2P_CloseConnections, "EOS_P2P_CloseConnections");
                sym(P2P_SendPacket, "EOS_P2P_SendPacket");
                sym(P2P_GetNextReceivedPacketSize, "EOS_P2P_GetNextReceivedPacketSize");
                sym(P2P_ReceivePacket, "EOS_P2P_ReceivePacket");
                return ok;
            }
        };

        struct Command
        {
            enum class Type : uint8_t { OpenHost, OpenClient, Close } type;
            std::string roomCode;
            std::string playerName;
        };

        struct OutPacket
        {
            uint16_t peerId = 0;
            std::vector<uint8_t> data;
        };

        struct InPacket
        {
            uint32_t virtualIp = 0;
            int virtualPort = VIRTUAL_PORT;
            std::vector<uint8_t> data;
        };

        struct EosSession
        {
            // Protected by mutex (shared between lobby/UI thread and IoLoop thread):
            std::mutex mutex;
            State state = State::Off;
            Error error = Error::None;
            std::string roomCode;
            bool forceRelay = false;
            std::deque<Command> commands;
            std::deque<OutPacket> outbound;
            std::deque<InPacket> inbound;

            // Owned strictly by the IoLoop thread:
            Api api;
            Config config;
            bool initialized = false;
            EOS_HPlatform platform = nullptr;
            EOS_HAuth auth = nullptr;
            EOS_HConnect connect = nullptr;
            EOS_HLobby lobby = nullptr;
            EOS_HP2P p2p = nullptr;
            EOS_ProductUserId localUser = nullptr;
            EOS_NotificationId connReqNotif = EOS_INVALID_NOTIFICATIONID;
            EOS_NotificationId authExpNotif = EOS_INVALID_NOTIFICATIONID;
            bool loggingIn = false;

            uint32_t generation = 0;
            bool isHost = false;
            bool wantRoom = false;
            std::string desiredRoom;
            std::string playerName = "CRASH";
            std::string activeLobbyId;
            EOS_HLobbySearch activeSearch = nullptr;
            EOS_HLobbyDetails pendingDetails = nullptr;
            uint64_t startedAt = 0;

            uint16_t nextPeerId = 1;
            std::unordered_map<uint16_t, EOS_ProductUserId> idToUser;
            std::unordered_map<std::string, uint16_t> strToId;
        };

        EosSession g_e;

        std::string UserIdStr(EosSession& e, EOS_ProductUserId id)
        {
            if (!id || !e.api.ProductUserId_ToString)
                return {};
            char buf[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
            int32_t len = sizeof(buf);
            if (e.api.ProductUserId_ToString(id, buf, &len) == EOS_EResult::EOS_Success)
                return std::string(buf);
            return {};
        }

        void SetPublicState(EosSession& e, State st, Error err = Error::None, const std::string* code = nullptr)
        {
            std::lock_guard lock(e.mutex);
            e.state = st;
            e.error = err;
            if (code)
                e.roomCode = *code;
        }

        uint16_t RegisterPeer(EosSession& e, EOS_ProductUserId remote, bool asHostPeer)
        {
            std::string key = UserIdStr(e, remote);
            if (key.empty())
                return 0xFFFFu;
            if (asHostPeer)
            {
                e.idToUser[0] = remote;
                e.strToId[key] = 0;
                return 0;
            }
            if (auto it = e.strToId.find(key); it != e.strToId.end())
                return it->second;
            uint16_t pid = e.nextPeerId++;
            if (pid == 0 || pid == 0xFFFFu)
                pid = e.nextPeerId = 1;
            e.idToUser[pid] = remote;
            e.strToId[key] = pid;
            Log("[eos] mapped peer %u -> %s", unsigned(pid), key.c_str());
            return pid;
        }

        EOS_P2P_SocketId MakeSocketId()
        {
            EOS_P2P_SocketId sid{};
            sid.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
            strncpy(sid.SocketName, SOCKET_NAME, sizeof(sid.SocketName) - 1);
            return sid;
        }

        void AcceptPeerP2P(EosSession& e, EOS_ProductUserId remote)
        {
            if (!e.p2p || !e.localUser || !remote)
                return;
            EOS_P2P_SocketId sid = MakeSocketId();
            EOS_P2P_AcceptConnectionOptions opt{};
            opt.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
            opt.LocalUserId = e.localUser;
            opt.RemoteUserId = remote;
            opt.SocketId = &sid;
            EOS_EResult r = e.api.P2P_AcceptConnection(e.p2p, &opt);
            if (r != EOS_EResult::EOS_Success)
                Log("[eos] P2P_AcceptConnection failed: %s", e.api.EResult_ToString(r));
        }

        void EOS_CALL OnEosLog(const EOS_LogMessage* msg)
        {
            if (!msg || !msg->Message)
                return;
            if (msg->Level <= EOS_ELogLevel::EOS_LOG_Warning)
                Log("[eos-sdk] [%s] %s", msg->Category ? msg->Category : "EOS", msg->Message);
        }

        void EOS_CALL OnIncomingConnection(const EOS_P2P_OnIncomingConnectionRequestInfo* info)
        {
            EosSession& e = g_e;
            if (!info || !info->RemoteUserId || !e.wantRoom)
                return;
            if (!info->SocketId || strcmp(info->SocketId->SocketName, SOCKET_NAME) != 0)
                return;
            AcceptPeerP2P(e, info->RemoteUserId);
            if (e.isHost)
                RegisterPeer(e, info->RemoteUserId, false);
        }

        void StartDesiredRoom(EosSession& e);
        void BeginConnectLogin(EosSession& e);

        void EOS_CALL OnAuthExpiration(const EOS_Connect_AuthExpirationCallbackInfo*)
        {
            Log("[eos] Connect token expiring soon -> refreshing");
            BeginConnectLogin(g_e);
        }

        void EOS_CALL OnCreateUserComplete(const EOS_Connect_CreateUserCallbackInfo* data)
        {
            EosSession& e = g_e;
            e.loggingIn = false;
            if (data && data->ResultCode == EOS_EResult::EOS_Success && data->LocalUserId)
            {
                e.localUser = data->LocalUserId;
                Log("[eos] created & logged in as %s", UserIdStr(e, e.localUser).c_str());
                if (e.wantRoom)
                    StartDesiredRoom(e);
            }
            else
            {
                Log("[eos] Connect_CreateUser failed: %s", data ? e.api.EResult_ToString(data->ResultCode) : "null");
                SetPublicState(e, State::Failed, Error::LoginFailed);
            }
        }

        void EOS_CALL OnConnectLoginComplete(const EOS_Connect_LoginCallbackInfo* data);

        void EOS_CALL OnCreateDeviceIdComplete(const EOS_Connect_CreateDeviceIdCallbackInfo* data)
        {
            EosSession& e = g_e;
            if (data && (data->ResultCode == EOS_EResult::EOS_Success || data->ResultCode == EOS_EResult::EOS_DuplicateNotAllowed))
            {
                EOS_Connect_Credentials creds{};
                creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
                creds.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
                creds.Token = nullptr;

                EOS_Connect_UserLoginInfo uinfo{};
                uinfo.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
                uinfo.DisplayName = e.playerName.empty() ? "CRASH" : e.playerName.c_str();

                EOS_Connect_LoginOptions opt{};
                opt.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
                opt.Credentials = &creds;
                opt.UserLoginInfo = &uinfo;
                e.api.Connect_Login(e.connect, &opt, nullptr, OnConnectLoginComplete);
                return;
            }
            e.loggingIn = false;
            Log("[eos] CreateDeviceId failed: %s", data ? e.api.EResult_ToString(data->ResultCode) : "null");
            SetPublicState(e, State::Failed, Error::LoginFailed);
        }

        void EOS_CALL OnConnectLoginComplete(const EOS_Connect_LoginCallbackInfo* data)
        {
            EosSession& e = g_e;
            if (!data)
            {
                e.loggingIn = false;
                SetPublicState(e, State::Failed, Error::LoginFailed);
                return;
            }
            if (data->ResultCode == EOS_EResult::EOS_Success && data->LocalUserId)
            {
                e.loggingIn = false;
                e.localUser = data->LocalUserId;
                Log("[eos] Connect login OK: %s", UserIdStr(e, e.localUser).c_str());

                if (e.connReqNotif == EOS_INVALID_NOTIFICATIONID)
                {
                    EOS_P2P_SocketId sid = MakeSocketId();
                    EOS_P2P_AddNotifyPeerConnectionRequestOptions popt{};
                    popt.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONREQUEST_API_LATEST;
                    popt.LocalUserId = e.localUser;
                    popt.SocketId = &sid;
                    e.connReqNotif = e.api.P2P_AddNotifyPeerConnectionRequest(e.p2p, &popt, nullptr, OnIncomingConnection);
                }
                if (e.wantRoom)
                    StartDesiredRoom(e);
                return;
            }
            if (data->ResultCode == EOS_EResult::EOS_InvalidUser && data->ContinuanceToken)
            {
                EOS_Connect_CreateUserOptions opt{};
                opt.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
                opt.ContinuanceToken = data->ContinuanceToken;
                e.api.Connect_CreateUser(e.connect, &opt, nullptr, OnCreateUserComplete);
                return;
            }
            if (data->ResultCode == EOS_EResult::EOS_NotFound)
            {
                EOS_Connect_CreateDeviceIdOptions dopt{};
                dopt.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
                dopt.DeviceModel = "CrashRecomp PC";
                e.api.Connect_CreateDeviceId(e.connect, &dopt, nullptr, OnCreateDeviceIdComplete);
                return;
            }
            e.loggingIn = false;
            Log("[eos] Connect login failed: %s", e.api.EResult_ToString(data->ResultCode));
            SetPublicState(e, State::Failed, Error::LoginFailed);
        }

        void EOS_CALL OnDevAuthLoginComplete(const EOS_Auth_LoginCallbackInfo* data)
        {
            EosSession& e = g_e;
            if (!data || data->ResultCode != EOS_EResult::EOS_Success)
            {
                e.loggingIn = false;
                Log("[eos] DevAuth login failed: %s", data ? e.api.EResult_ToString(data->ResultCode) : "null");
                SetPublicState(e, State::Failed, Error::LoginFailed);
                return;
            }
            EOS_Auth_CopyUserAuthTokenOptions topt{};
            topt.ApiVersion = EOS_AUTH_COPYUSERAUTHTOKEN_API_LATEST;
            EOS_Auth_Token* token = nullptr;
            if (e.api.Auth_CopyUserAuthToken(e.auth, &topt, data->LocalUserId, &token) != EOS_EResult::EOS_Success || !token)
            {
                e.loggingIn = false;
                SetPublicState(e, State::Failed, Error::LoginFailed);
                return;
            }
            EOS_Connect_Credentials creds{};
            creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
            creds.Type = EOS_EExternalCredentialType::EOS_ECT_EPIC;
            creds.Token = token->AccessToken;

            EOS_Connect_LoginOptions lopt{};
            lopt.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
            lopt.Credentials = &creds;
            lopt.UserLoginInfo = nullptr;
            e.api.Connect_Login(e.connect, &lopt, nullptr, OnConnectLoginComplete);
            e.api.Auth_Token_Release(token);
        }

        void BeginConnectLogin(EosSession& e)
        {
            if (e.loggingIn || !e.connect)
                return;
            e.loggingIn = true;

            // Optional DevAuthTool for testing 2 instances on the same PC:
            // CRASH_EOS_DEVAUTH="localhost:6547:UserA"
            if (const char* devAuth = getenv("CRASH_EOS_DEVAUTH"); devAuth && *devAuth && e.auth)
            {
                std::string spec(devAuth);
                size_t lastColon = spec.rfind(':');
                if (lastColon != std::string::npos && lastColon > 0)
                {
                    std::string hostPort = spec.substr(0, lastColon);
                    std::string credName = spec.substr(lastColon + 1);
                    EOS_Auth_Credentials creds{};
                    creds.ApiVersion = EOS_AUTH_CREDENTIALS_API_LATEST;
                    creds.Type = EOS_ELoginCredentialType::EOS_LCT_Developer;
                    creds.Id = hostPort.c_str();
                    creds.Token = credName.c_str();

                    EOS_Auth_LoginOptions opt{};
                    opt.ApiVersion = EOS_AUTH_LOGIN_API_LATEST;
                    opt.Credentials = &creds;
                    opt.ScopeFlags = EOS_EAuthScopeFlags::EOS_AS_BasicProfile;
                    Log("[eos] logging in via DevAuthTool (%s, %s)", hostPort.c_str(), credName.c_str());
                    e.api.Auth_Login(e.auth, &opt, nullptr, OnDevAuthLoginComplete);
                    return;
                }
            }

            // Default zero-account flow: anonymous Device ID.
            EOS_Connect_Credentials creds{};
            creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
            creds.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
            creds.Token = nullptr;

            EOS_Connect_UserLoginInfo uinfo{};
            uinfo.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
            uinfo.DisplayName = e.playerName.empty() ? "CRASH" : e.playerName.c_str();

            EOS_Connect_LoginOptions opt{};
            opt.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
            opt.Credentials = &creds;
            opt.UserLoginInfo = &uinfo;
            e.api.Connect_Login(e.connect, &opt, nullptr, OnConnectLoginComplete);
        }

        bool EnsurePlatform(EosSession& e)
        {
            if (e.platform)
                return true;
            e.config = LoadConfig();
            if (!e.config.Valid())
            {
                Log("[eos] missing credentials (eos.toml / CRASH_EOS_* / eos_local.h)");
                return false;
            }
            std::filesystem::path dll = FindDllPath();
            if (dll.empty() || !e.api.Load(dll))
                return false;

            if (!e.initialized)
            {
                EOS_InitializeOptions iopt{};
                iopt.ApiVersion = EOS_INITIALIZE_API_LATEST;
                iopt.ProductName = "CrashRecomp";
                iopt.ProductVersion = "1.10";
                EOS_EResult r = e.api.Initialize(&iopt);
                if (r != EOS_EResult::EOS_Success && r != EOS_EResult::EOS_AlreadyConfigured)
                {
                    Log("[eos] EOS_Initialize failed: %s", e.api.EResult_ToString(r));
                    return false;
                }
                e.api.Logging_SetCallback(OnEosLog);
                e.api.Logging_SetLogLevel(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES, EOS_ELogLevel::EOS_LOG_Warning);
                e.initialized = true;
            }

            std::filesystem::path cacheDir = paths::UserData().empty() ? std::filesystem::temp_directory_path() / "crashrecomp_eos"
                                                                       : paths::UserData() / "eos_cache";
            std::error_code ec;
            std::filesystem::create_directories(cacheDir, ec);
            std::string cacheStr = cacheDir.string();

            EOS_Platform_Options popt{};
            popt.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
            popt.ProductId = e.config.productId.c_str();
            popt.SandboxId = e.config.sandboxId.c_str();
            popt.DeploymentId = e.config.deploymentId.c_str();
            popt.ClientCredentials.ClientId = e.config.clientId.c_str();
            popt.ClientCredentials.ClientSecret = e.config.clientSecret.c_str();
            popt.bIsServer = EOS_FALSE;
            popt.CacheDirectory = cacheStr.c_str();
            // Never hook Vulkan with Epic Social Overlay (zero interference, anonymous DeviceID auth).
            popt.Flags = EOS_PF_DISABLE_OVERLAY | EOS_PF_DISABLE_SOCIAL_OVERLAY;
            e.platform = e.api.Platform_Create(&popt);
            if (!e.platform)
            {
                Log("[eos] EOS_Platform_Create failed");
                return false;
            }
            e.auth = e.api.Platform_GetAuthInterface(e.platform);
            e.connect = e.api.Platform_GetConnectInterface(e.platform);
            e.lobby = e.api.Platform_GetLobbyInterface(e.platform);
            e.p2p = e.api.Platform_GetP2PInterface(e.platform);

            if (e.connect && e.authExpNotif == EOS_INVALID_NOTIFICATIONID)
            {
                EOS_Connect_AddNotifyAuthExpirationOptions aopt{};
                aopt.ApiVersion = EOS_CONNECT_ADDNOTIFYAUTHEXPIRATION_API_LATEST;
                e.authExpNotif = e.api.Connect_AddNotifyAuthExpiration(e.connect, &aopt, nullptr, OnAuthExpiration);
            }

            EOS_P2P_SetRelayControlOptions ropt{};
            ropt.ApiVersion = EOS_P2P_SETRELAYCONTROL_API_LATEST;
            if (e.config.relayControl == "force")
                ropt.RelayControl = EOS_ERelayControl::EOS_RC_ForceRelays;
            else if (e.config.relayControl == "no")
                ropt.RelayControl = EOS_ERelayControl::EOS_RC_NoRelays;
            else
                ropt.RelayControl = EOS_ERelayControl::EOS_RC_AllowRelays;
            e.api.P2P_SetRelayControl(e.p2p, &ropt);
            {
                std::lock_guard lock(e.mutex);
                e.forceRelay = ropt.RelayControl == EOS_ERelayControl::EOS_RC_ForceRelays;
            }
            Log("[eos] platform initialized (relay_control=%s)", e.config.relayControl.c_str());
            return true;
        }

        void EOS_CALL OnUpdateLobbyComplete(const EOS_Lobby_UpdateLobbyCallbackInfo* data)
        {
            EosSession& e = g_e;
            uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(data ? data->ClientData : nullptr));
            if (!data || gen != e.generation || !e.wantRoom)
                return;
            if (data->ResultCode == EOS_EResult::EOS_Success)
            {
                SetPublicState(e, State::Connected, Error::None, &e.desiredRoom);
                Log("[eos] room %s ready (lobby %s)", relay::FormatRoomCode(e.desiredRoom).c_str(), e.activeLobbyId.c_str());
            }
            else
            {
                Log("[eos] UpdateLobby failed: %s", e.api.EResult_ToString(data->ResultCode));
                SetPublicState(e, State::Failed, Error::InitFailed);
            }
        }

        void EOS_CALL OnCreateLobbyComplete(const EOS_Lobby_CreateLobbyCallbackInfo* data)
        {
            EosSession& e = g_e;
            uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(data ? data->ClientData : nullptr));
            if (!data || gen != e.generation || !e.wantRoom)
                return;
            if (data->ResultCode != EOS_EResult::EOS_Success || !data->LobbyId)
            {
                Log("[eos] CreateLobby failed: %s", e.api.EResult_ToString(data->ResultCode));
                SetPublicState(e, State::Failed, Error::InitFailed);
                return;
            }
            e.activeLobbyId = data->LobbyId;

            EOS_Lobby_UpdateLobbyModificationOptions mopt{};
            mopt.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
            mopt.LobbyId = e.activeLobbyId.c_str();
            mopt.LocalUserId = e.localUser;
            EOS_HLobbyModification mod = nullptr;
            if (e.api.Lobby_UpdateLobbyModification(e.lobby, &mopt, &mod) != EOS_EResult::EOS_Success || !mod)
            {
                SetPublicState(e, State::Failed, Error::InitFailed);
                return;
            }
            EOS_Lobby_AttributeData attr{};
            attr.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
            attr.Key = ATTR_ROOM_CODE;
            attr.ValueType = EOS_EAttributeType::EOS_AT_STRING;
            attr.Value.AsUtf8 = e.desiredRoom.c_str();

            EOS_LobbyModification_AddAttributeOptions aopt{};
            aopt.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
            aopt.Attribute = &attr;
            aopt.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
            e.api.LobbyModification_AddAttribute(mod, &aopt);

            EOS_Lobby_UpdateLobbyOptions uopt{};
            uopt.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
            uopt.LobbyModificationHandle = mod;
            e.api.Lobby_UpdateLobby(e.lobby, &uopt, reinterpret_cast<void*>(uintptr_t(gen)), OnUpdateLobbyComplete);
            e.api.LobbyModification_Release(mod);
        }

        void EOS_CALL OnJoinLobbyComplete(const EOS_Lobby_JoinLobbyCallbackInfo* data)
        {
            EosSession& e = g_e;
            uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(data ? data->ClientData : nullptr));
            if (e.pendingDetails)
            {
                e.api.LobbyDetails_Release(e.pendingDetails);
                e.pendingDetails = nullptr;
            }
            if (!data || gen != e.generation || !e.wantRoom)
                return;
            if (data->ResultCode == EOS_EResult::EOS_Success && data->LobbyId)
            {
                e.activeLobbyId = data->LobbyId;
                SetPublicState(e, State::Connected, Error::None, &e.desiredRoom);
                Log("[eos] joined room %s (lobby %s)", relay::FormatRoomCode(e.desiredRoom).c_str(), e.activeLobbyId.c_str());
            }
            else
            {
                Error err = data->ResultCode == EOS_EResult::EOS_Lobby_TooManyPlayers ? Error::RoomFull : Error::RoomNotFound;
                Log("[eos] JoinLobby failed: %s", e.api.EResult_ToString(data->ResultCode));
                SetPublicState(e, State::Failed, err);
            }
        }

        void EOS_CALL OnLobbySearchComplete(const EOS_LobbySearch_FindCallbackInfo* data)
        {
            EosSession& e = g_e;
            uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(data ? data->ClientData : nullptr));
            if (!data || gen != e.generation || !e.wantRoom || !e.activeSearch)
                return;
            EOS_HLobbySearch search = e.activeSearch;
            e.activeSearch = nullptr;

            if (data->ResultCode != EOS_EResult::EOS_Success)
            {
                Log("[eos] LobbySearch_Find failed: %s", e.api.EResult_ToString(data->ResultCode));
                e.api.LobbySearch_Release(search);
                SetPublicState(e, State::Failed, Error::RoomNotFound);
                return;
            }
            EOS_LobbySearch_GetSearchResultCountOptions copt{};
            copt.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
            uint32_t count = e.api.LobbySearch_GetSearchResultCount(search, &copt);
            if (count == 0)
            {
                Log("[eos] room %s not found", relay::FormatRoomCode(e.desiredRoom).c_str());
                e.api.LobbySearch_Release(search);
                SetPublicState(e, State::Failed, Error::RoomNotFound);
                return;
            }
            EOS_LobbySearch_CopySearchResultByIndexOptions ropt{};
            ropt.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
            ropt.LobbyIndex = 0;
            EOS_HLobbyDetails details = nullptr;
            if (e.api.LobbySearch_CopySearchResultByIndex(search, &ropt, &details) != EOS_EResult::EOS_Success || !details)
            {
                e.api.LobbySearch_Release(search);
                SetPublicState(e, State::Failed, Error::RoomNotFound);
                return;
            }
            e.api.LobbySearch_Release(search);

            EOS_LobbyDetails_GetLobbyOwnerOptions oopt{};
            oopt.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
            EOS_ProductUserId owner = e.api.LobbyDetails_GetLobbyOwner(details, &oopt);
            if (!owner || !e.api.ProductUserId_IsValid(owner))
            {
                e.api.LobbyDetails_Release(details);
                SetPublicState(e, State::Failed, Error::RoomNotFound);
                return;
            }
            RegisterPeer(e, owner, true);
            AcceptPeerP2P(e, owner);

            e.pendingDetails = details;
            EOS_Lobby_JoinLobbyOptions jopt{};
            jopt.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
            jopt.LobbyDetailsHandle = details;
            jopt.LocalUserId = e.localUser;
            jopt.bPresenceEnabled = EOS_FALSE;
            e.api.Lobby_JoinLobby(e.lobby, &jopt, reinterpret_cast<void*>(uintptr_t(gen)), OnJoinLobbyComplete);
        }

        void StartDesiredRoom(EosSession& e)
        {
            if (!e.localUser || !e.lobby)
                return;
            e.startedAt = mp::NowMs();
            SetPublicState(e, State::Connecting);
            uint32_t gen = e.generation;
            if (e.isHost)
            {
                EOS_Lobby_CreateLobbyOptions copt{};
                copt.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
                copt.LocalUserId = e.localUser;
                copt.MaxLobbyMembers = mp::MAX_PLAYERS;
                copt.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
                copt.bPresenceEnabled = EOS_FALSE;
                copt.bAllowInvites = EOS_FALSE;
                copt.BucketId = BUCKET_ID;
                e.api.Lobby_CreateLobby(e.lobby, &copt, reinterpret_cast<void*>(uintptr_t(gen)), OnCreateLobbyComplete);
            }
            else
            {
                EOS_Lobby_CreateLobbySearchOptions sopt{};
                sopt.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
                sopt.MaxResults = 4;
                if (e.api.Lobby_CreateLobbySearch(e.lobby, &sopt, &e.activeSearch) != EOS_EResult::EOS_Success || !e.activeSearch)
                {
                    SetPublicState(e, State::Failed, Error::InitFailed);
                    return;
                }
                EOS_Lobby_AttributeData attr{};
                attr.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
                attr.Key = ATTR_ROOM_CODE;
                attr.ValueType = EOS_EAttributeType::EOS_AT_STRING;
                attr.Value.AsUtf8 = e.desiredRoom.c_str();

                EOS_LobbySearch_SetParameterOptions popt{};
                popt.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
                popt.Parameter = &attr;
                popt.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
                e.api.LobbySearch_SetParameter(e.activeSearch, &popt);

                EOS_LobbySearch_FindOptions fopt{};
                fopt.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
                fopt.LocalUserId = e.localUser;
                e.api.LobbySearch_Find(e.activeSearch, &fopt, reinterpret_cast<void*>(uintptr_t(gen)), OnLobbySearchComplete);
            }
        }

        void CloseActiveRoomOnIoThread(EosSession& e)
        {
            e.generation++;
            e.wantRoom = false;
            if (e.activeSearch)
            {
                e.api.LobbySearch_Release(e.activeSearch);
                e.activeSearch = nullptr;
            }
            if (e.pendingDetails)
            {
                e.api.LobbyDetails_Release(e.pendingDetails);
                e.pendingDetails = nullptr;
            }
            if (e.p2p && e.localUser)
            {
                EOS_P2P_SocketId sid = MakeSocketId();
                EOS_P2P_CloseConnectionsOptions copt{};
                copt.ApiVersion = EOS_P2P_CLOSECONNECTIONS_API_LATEST;
                copt.LocalUserId = e.localUser;
                copt.SocketId = &sid;
                e.api.P2P_CloseConnections(e.p2p, &copt);
            }
            if (e.lobby && e.localUser && !e.activeLobbyId.empty())
            {
                if (e.isHost)
                {
                    EOS_Lobby_DestroyLobbyOptions dopt{};
                    dopt.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
                    dopt.LocalUserId = e.localUser;
                    dopt.LobbyId = e.activeLobbyId.c_str();
                    e.api.Lobby_DestroyLobby(e.lobby, &dopt, nullptr, [](const EOS_Lobby_DestroyLobbyCallbackInfo*) {});
                }
                else
                {
                    EOS_Lobby_LeaveLobbyOptions lopt{};
                    lopt.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
                    lopt.LocalUserId = e.localUser;
                    lopt.LobbyId = e.activeLobbyId.c_str();
                    e.api.Lobby_LeaveLobby(e.lobby, &lopt, nullptr, [](const EOS_Lobby_LeaveLobbyCallbackInfo*) {});
                }
                Log("[eos] room %s closed", relay::FormatRoomCode(e.desiredRoom).c_str());
                e.activeLobbyId.clear();
            }
            e.desiredRoom.clear();
            e.idToUser.clear();
            e.strToId.clear();
            e.nextPeerId = 1;
            {
                std::lock_guard lock(e.mutex);
                e.state = State::Off;
                e.error = Error::None;
                e.roomCode.clear();
                e.outbound.clear();
                e.inbound.clear();
            }
        }
#endif
    }

    bool Available()
    {
#ifdef CRASH_HAVE_EOS
        if (DisabledByEnv())
            return false;
        return LoadConfig().Valid() && !FindDllPath().empty();
#else
        return false;
#endif
    }

    bool OpenHost(const std::string& playerName)
    {
#ifdef CRASH_HAVE_EOS
        if (!Available())
            return false;
        std::string code = GenerateRoomCode();
        {
            std::lock_guard lock(g_e.mutex);
            g_e.state = State::Initializing;
            g_e.error = Error::None;
            g_e.roomCode.clear();
            g_e.commands.push_back({ Command::Type::OpenHost, code, playerName });
        }
        return true;
#else
        (void)playerName;
        return false;
#endif
    }

    bool OpenClient(const std::string& clean6, const std::string& playerName)
    {
#ifdef CRASH_HAVE_EOS
        if (!Available())
            return false;
        std::string norm;
        if (!relay::NormalizeRoomCode(clean6, norm))
            return false;
        {
            std::lock_guard lock(g_e.mutex);
            g_e.state = State::Initializing;
            g_e.error = Error::None;
            g_e.roomCode = norm;
            g_e.commands.push_back({ Command::Type::OpenClient, norm, playerName });
        }
        return true;
#else
        (void)clean6;
        (void)playerName;
        return false;
#endif
    }

    void Close()
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        if (g_e.state == State::Off && g_e.commands.empty())
            return;
        g_e.state = State::Off;
        g_e.error = Error::None;
        g_e.roomCode.clear();
        g_e.outbound.clear();
        g_e.inbound.clear();
        g_e.commands.push_back({ Command::Type::Close, {}, {} });
#endif
    }

    State GetState()
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        return g_e.state;
#else
        return State::Off;
#endif
    }

    Error LastError()
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        return g_e.error;
#else
        return Error::NotAvailable;
#endif
    }

    std::string RoomCode()
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        return g_e.roomCode.size() == 6 ? relay::FormatRoomCode(g_e.roomCode) : std::string();
#else
        return {};
#endif
    }

    const char* StatusText(bool pt)
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        switch (g_e.state)
        {
        case State::Initializing:
        case State::Connecting:
            return pt ? "Internet: conectando a Epic P2P..." : "Internet: connecting to Epic P2P...";
        case State::Connected:
            return g_e.forceRelay ? (pt ? "Internet: online (Epic Relay)" : "Internet: online (Epic Relay)")
                                  : (pt ? "Internet: online (Epic P2P)" : "Internet: online (Epic P2P)");
        case State::Failed:
            return pt ? "Internet: Epic P2P indisponivel" : "Internet: Epic P2P unreachable";
        default:
            return "";
        }
#else
        (void)pt;
        return "";
#endif
    }

    void SendToVirtual(uint32_t virtualIp, const void* data, size_t size)
    {
#ifdef CRASH_HAVE_EOS
        if (!IsVirtual(virtualIp) || !data || !size || size > EOS_P2P_MAX_PACKET_SIZE)
            return;
        uint16_t peerId = uint16_t(virtualIp & 0xFFFFu);
        std::lock_guard lock(g_e.mutex);
        if (g_e.state != State::Connected)
            return;
        if (g_e.outbound.size() >= 1024)
            g_e.outbound.pop_front();
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        g_e.outbound.push_back({ peerId, std::vector<uint8_t>(bytes, bytes + size) });
#else
        (void)virtualIp;
        (void)data;
        (void)size;
#endif
    }

    void IoTick()
    {
#ifdef CRASH_HAVE_EOS
        EosSession& e = g_e;
        std::deque<Command> cmds;
        std::deque<OutPacket> sends;
        {
            std::lock_guard lock(e.mutex);
            cmds.swap(e.commands);
            sends.swap(e.outbound);
        }

        for (const Command& c : cmds)
        {
            if (c.type == Command::Type::Close)
            {
                CloseActiveRoomOnIoThread(e);
                continue;
            }
            CloseActiveRoomOnIoThread(e);
            if (!EnsurePlatform(e))
            {
                SetPublicState(e, State::Failed, Error::InitFailed);
                continue;
            }
            e.isHost = (c.type == Command::Type::OpenHost);
            e.wantRoom = true;
            e.desiredRoom = c.roomCode;
            e.playerName = c.playerName.empty() ? "CRASH" : c.playerName;
            e.startedAt = mp::NowMs();
            if (e.localUser)
                StartDesiredRoom(e);
            else
            {
                SetPublicState(e, State::Initializing);
                BeginConnectLogin(e);
            }
        }

        if (!e.platform)
            return;

        e.api.Platform_Tick(e.platform);

        // Connection timeout guard.
        {
            State cur = GetState();
            if (e.wantRoom && (cur == State::Initializing || cur == State::Connecting) &&
                e.startedAt && mp::NowMs() - e.startedAt > CONNECT_TIMEOUT_MS)
            {
                Log("[eos] room %s timed out", relay::FormatRoomCode(e.desiredRoom).c_str());
                SetPublicState(e, State::Failed, Error::Timeout);
                e.wantRoom = false;
            }
        }

        // Flush outbound P2P queue.
        if (e.p2p && e.localUser && !sends.empty())
        {
            EOS_P2P_SocketId sid = MakeSocketId();
            for (const OutPacket& p : sends)
            {
                auto it = e.idToUser.find(p.peerId);
                if (it == e.idToUser.end() || !it->second)
                    continue;
                // Lobby/jack/hit/stage control packets use reliable channel 1; high-rate snapshots/pads use unreliable channel 0.
                bool reliable = false;
                if (p.data.size() >= 4)
                {
                    uint32_t magic = uint32_t(p.data[0]) << 24 | uint32_t(p.data[1]) << 16 | uint32_t(p.data[2]) << 8 | p.data[3];
                    reliable = (magic == mp::lobby::MAGIC || magic == 0x434D4A31u || magic == 0x434D4831u || magic == 0x434D4731u);
                }
                EOS_P2P_SendPacketOptions sopt{};
                sopt.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
                sopt.LocalUserId = e.localUser;
                sopt.RemoteUserId = it->second;
                sopt.SocketId = &sid;
                sopt.Channel = reliable ? 1 : 0;
                sopt.DataLengthBytes = uint32_t(p.data.size());
                sopt.Data = p.data.data();
                sopt.bAllowDelayedDelivery = EOS_TRUE;
                sopt.Reliability = reliable ? EOS_EPacketReliability::EOS_PR_ReliableOrdered
                                            : EOS_EPacketReliability::EOS_PR_UnreliableUnordered;
                sopt.bDisableAutoAcceptConnection = EOS_FALSE;
                e.api.P2P_SendPacket(e.p2p, &sopt);
            }
        }

        // Drain inbound P2P packets into inbound queue.
        if (e.p2p && e.localUser && e.wantRoom)
        {
            std::vector<uint8_t> buf(EOS_P2P_MAX_PACKET_SIZE);
            for (int n = 0; n < 128; ++n)
            {
                EOS_P2P_GetNextReceivedPacketSizeOptions szOpt{};
                szOpt.ApiVersion = EOS_P2P_GETNEXTRECEIVEDPACKETSIZE_API_LATEST;
                szOpt.LocalUserId = e.localUser;
                szOpt.RequestedChannel = nullptr;
                uint32_t nextSize = 0;
                if (e.api.P2P_GetNextReceivedPacketSize(e.p2p, &szOpt, &nextSize) != EOS_EResult::EOS_Success)
                    break;
                if (nextSize == 0 || nextSize > buf.size())
                    buf.resize(std::max<size_t>(nextSize, EOS_P2P_MAX_PACKET_SIZE));

                EOS_P2P_ReceivePacketOptions ropt{};
                ropt.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
                ropt.LocalUserId = e.localUser;
                ropt.MaxDataSizeBytes = uint32_t(buf.size());
                ropt.RequestedChannel = nullptr;

                EOS_ProductUserId peer = nullptr;
                EOS_P2P_SocketId outSid{};
                uint8_t outChannel = 0;
                uint32_t bytesWritten = 0;
                if (e.api.P2P_ReceivePacket(e.p2p, &ropt, &peer, &outSid, &outChannel, buf.data(), &bytesWritten) != EOS_EResult::EOS_Success)
                    break;
                if (!peer || !bytesWritten)
                    continue;
                uint16_t pid = RegisterPeer(e, peer, !e.isHost);
                if (pid == 0xFFFFu)
                    continue;
                std::lock_guard lock(e.mutex);
                if (e.inbound.size() >= 2048)
                    e.inbound.pop_front();
                e.inbound.push_back({ VirtualIp(pid), VIRTUAL_PORT, std::vector<uint8_t>(buf.data(), buf.data() + bytesWritten) });
            }
        }
#endif
    }

    bool PopPacket(uint32_t& outVirtualIp, int& outVirtualPort, std::vector<uint8_t>& outPayload)
    {
#ifdef CRASH_HAVE_EOS
        std::lock_guard lock(g_e.mutex);
        if (g_e.inbound.empty())
            return false;
        InPacket p = std::move(g_e.inbound.front());
        g_e.inbound.pop_front();
        outVirtualIp = p.virtualIp;
        outVirtualPort = p.virtualPort;
        outPayload = std::move(p.data);
        return true;
#else
        (void)outVirtualIp;
        (void)outVirtualPort;
        (void)outPayload;
        return false;
#endif
    }
}
