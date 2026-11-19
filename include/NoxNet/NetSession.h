#pragma once

#include "NoxNet/INetWorldAdapter.h"
#include "NoxNet/NetProtocol.h"
#include "NoxNet/NetTransport.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

// A game session: a dedicated or listen server, or a client, with world replication via INetWorldAdapter.
// Call around the host's frame: Receive(dt) -> simulate world -> AfterScene(dt) -> Send().
namespace NoxNet
{
    class NetServer;
    class NetClient;
    class NetReplication;

    enum class SessionRole : uint8_t { DedicatedServer, ListenServer, Client };

    struct NetSessionConfig
    {
        SessionRole Role = SessionRole::ListenServer;
        uint16_t Port = DefaultPort;      // servers
        std::string Address;              // clients: host[:port] or loopback:<port>
        std::string PlayerName = "Player";
        std::string ServerName = "Nox server";
        uint32_t MaxClients = 16;         // servers (0: default)
        NetCompatibility Compatibility;
        NetEmulation Emulation;
        float SnapshotRate = 0.0f;        // servers (0: default 30 Hz)
        float ClientRate = 0.0f;          // servers (0: default 100 KB/s)
        double ConnectRetrySeconds = 0.0; // clients: retry initial failed connection for this long
        bool UseLoopback = false;         // servers: use LoopbackTransport instead of GNS UDP
        bool DebugTrace = false;
        bool LagCompensation = true;
    };

    class NetSession
    {
    public:
        NetSession() = default;
        explicit NetSession(NetSessionConfig config);
        ~NetSession();

        NetSession(const NetSession&) = delete;
        NetSession& operator=(const NetSession&) = delete;

        // Start using the configured role and parameters.
        bool Start();

        // Direct session lifecycle methods (replacing console commands).
        bool Host(uint16_t port = DefaultPort, bool dedicated = false, bool useLoopback = false);
        bool Join(std::string_view address, std::string_view playerName = "Player");
        void Leave();
        std::string Status() const { return Describe(); }

        void SetEmulation(const NetEmulation& emulation);
        void SetWorldAdapter(INetWorldAdapter* adapter);
        INetWorldAdapter* GetWorldAdapter() const { return m_Adapter; }

        // Server: fills Welcome fields (scene handle, server tick, etc.).
        std::function<void(NetWelcome&)> FillWelcome;
        // Client: joined -- host loads `sceneHandle`. Return false to abort with ContentMismatch.
        std::function<bool(uint64_t sceneHandle)> OnJoined;
        // Client: session ended. `wasJoined` is true if it had completed the handshake.
        std::function<void(DisconnectReason reason, const std::string& text, bool wasJoined)> OnLeft;

        void Receive(float deltaTime);
        void AfterScene(float deltaTime);
        void Send();

        SessionRole GetRole() const { return m_Config.Role; }
        const NetSessionConfig& GetConfig() const { return m_Config; }
        bool IsServer() const { return m_Config.Role != SessionRole::Client; }
        bool IsRunning() const { return m_Server != nullptr || m_Client != nullptr; }
        NetServer* GetServer() const { return m_Server.get(); }
        NetClient* GetClient() const { return m_Client.get(); }
        NetReplication* GetReplication() const { return m_Replication.get(); }

        // One-line human-readable status summary.
        std::string Describe() const;

    private:
        void OnConnected(const NetWelcome& welcome);
        void OnDisconnected(DisconnectReason reason, const std::string& text);
        void ApplyReplicationSettings();

        NetSessionConfig m_Config;
        INetWorldAdapter* m_Adapter = nullptr;
        std::unique_ptr<NetServer> m_Server;
        std::unique_ptr<NetClient> m_Client;
        std::unique_ptr<NetReplication> m_Replication;
        double m_StartedAt = 0.0;
        double m_RetryAt = 0.0;
        bool m_EverJoined = false;
        float m_StatusTimer = 0.0f;
    };
}

namespace Nox::Net
{
    using namespace NoxNet;
}
