#include "NoxNet/NetSession.h"

#include "NoxNet/NetClient.h"
#include "NoxNet/NetLog.h"
#include "NoxNet/NetReplication.h"
#include "NoxNet/NetServer.h"

#include <algorithm>
#include <format>

namespace NoxNet
{
    namespace
    {
        std::string Quality(float quality)
        {
            return quality < 0.0f ? std::string("unknown") : std::format("{:.0f} %", quality * 100.0f);
        }

        std::string DescribeEmulation(const NetEmulation& emulation)
        {
            return std::format("{:.0f} ms lag, {:.0f} ms jitter, {:.1f} % loss (each direction)",
                               emulation.LagMs, emulation.JitterMs, emulation.LossPercent);
        }

        constexpr double RetryIntervalSeconds = 0.5;
    }

    NetSession::NetSession(NetSessionConfig config)
        : m_Config(std::move(config))
    {
    }

    NetSession::~NetSession()
    {
        Leave();
    }

    void NetSession::Leave()
    {
        // Replication first (it holds callbacks into server/client), then client/server.
        m_Replication.reset();
        m_Client.reset();
        m_Server.reset();
        m_RetryAt = 0.0;
        m_EverJoined = false;
        m_StatusTimer = 0.0f;
    }

    bool NetSession::Host(uint16_t port, bool dedicated, bool useLoopback)
    {
        Leave();
        m_Config.Role = dedicated ? SessionRole::DedicatedServer : SessionRole::ListenServer;
        m_Config.Port = port;
        m_Config.UseLoopback = useLoopback;
        return Start();
    }

    bool NetSession::Join(std::string_view address, std::string_view playerName)
    {
        Leave();
        m_Config.Role = SessionRole::Client;
        m_Config.Address = std::string(address);
        if (!playerName.empty())
            m_Config.PlayerName = std::string(playerName);
        return Start();
    }

    void NetSession::SetEmulation(const NetEmulation& emulation)
    {
        m_Config.Emulation = emulation;
        if (m_Server)
            m_Server->SetEmulation(emulation);
        if (m_Client)
            m_Client->SetEmulation(emulation);
    }

    void NetSession::SetWorldAdapter(INetWorldAdapter* adapter)
    {
        m_Adapter = adapter;
        if (m_Replication)
            m_Replication->SetWorldAdapter(adapter);
    }

    void NetSession::ApplyReplicationSettings()
    {
        if (!m_Replication)
            return;
        if (m_Adapter)
            m_Replication->SetWorldAdapter(m_Adapter);
        m_Replication->SetDebugTrace(m_Config.DebugTrace);
        if (m_Replication->GetMode() == NetReplication::Mode::Server)
            m_Replication->SetLagCompensation(m_Config.LagCompensation);
    }

    bool NetSession::Start()
    {
        Leave();
        m_StartedAt = NetNow();

        if (m_Config.Role == SessionRole::Client)
        {
            NetClientConfig config;
            config.Compatibility = m_Config.Compatibility;
            config.PlayerName = m_Config.PlayerName.empty() ? std::string("Player") : m_Config.PlayerName;
            m_Client = std::make_unique<NetClient>(std::move(config));
            m_Client->SetEmulation(m_Config.Emulation);
            m_Client->OnConnected = [this](const NetWelcome& welcome) { OnConnected(welcome); };
            m_Client->OnDisconnected = [this](DisconnectReason reason, const std::string& text) { OnDisconnected(reason, text); };
            if (m_Config.Emulation.IsActive())
                LogInfo("Net: network emulation {}", DescribeEmulation(m_Config.Emulation));
            return m_Client->Connect(m_Config.Address);
        }

        NetServerConfig config;
        config.Port = m_Config.Port;
        config.Compatibility = m_Config.Compatibility;
        config.ServerName = m_Config.ServerName.empty() ? std::string("Nox server") : m_Config.ServerName;
        if (m_Config.MaxClients > 0)
            config.MaxClients = m_Config.MaxClients;

        m_Server = std::make_unique<NetServer>(std::move(config));
        m_Server->FillWelcome = [this](NetWelcome& welcome)
        {
            if (FillWelcome)
                FillWelcome(welcome);
        };

        if (!m_Server->AddTransport(CreateTransport(m_Config.UseLoopback)))
        {
            LogError("Net: the server cannot accept clients (port {} is taken or cannot be opened)", m_Config.Port);
            m_Server.reset();
            return false;
        }

        if (m_Config.Emulation.IsActive())
        {
            m_Server->SetEmulation(m_Config.Emulation);
            LogInfo("Net: network emulation {}", DescribeEmulation(m_Config.Emulation));
        }

        m_Replication = std::make_unique<NetReplication>(*m_Server);
        ApplyReplicationSettings();
        if (m_Config.SnapshotRate > 0.0f)
            m_Replication->SetSnapshotRate(m_Config.SnapshotRate);
        if (m_Config.ClientRate > 0.0f)
            m_Replication->SetClientRate(m_Config.ClientRate);

        LogInfo("Net: replicating at {:.0f} snapshots/s, up to {:.0f} KB/s per client",
                m_Replication->GetSnapshotRate(), m_Replication->GetClientRate() / 1024.0f);
        return true;
    }

    void NetSession::OnConnected(const NetWelcome& welcome)
    {
        m_Replication = std::make_unique<NetReplication>(*m_Client);
        ApplyReplicationSettings();
        if (OnJoined && !OnJoined(welcome.SceneHandle))
        {
            m_Replication.reset();
            m_Client->Disconnect(DisconnectReason::ContentMismatch,
                                 std::format("the client rejected the server's scene {}", welcome.SceneHandle));
            return;
        }
        m_EverJoined = true;
        m_StatusTimer = 0.0f;
    }

    void NetSession::OnDisconnected(DisconnectReason reason, const std::string& text)
    {
        const bool wasJoined = m_Replication != nullptr;
        m_Replication.reset();
        if (!m_EverJoined && reason == DisconnectReason::ConnectionFailed &&
            NetNow() - m_StartedAt < m_Config.ConnectRetrySeconds)
        {
            m_RetryAt = NetNow() + RetryIntervalSeconds;
            return;
        }
        if (OnLeft)
            OnLeft(reason, text, wasJoined);
    }

    void NetSession::Receive(float deltaTime)
    {
        if (m_Server)
            m_Server->Update();
        if (m_Client)
        {
            if (m_RetryAt > 0.0 && NetNow() >= m_RetryAt)
            {
                m_RetryAt = 0.0;
                m_Client->Connect(m_Config.Address);
            }
            m_Client->Update();
        }
        if (m_Replication)
        {
            m_Replication->TraceFrame(deltaTime);
            m_Replication->Interpolate();
        }

        if (m_Client && m_Client->IsConnected())
        {
            m_StatusTimer += deltaTime;
            if (m_StatusTimer >= 10.0f)
            {
                m_StatusTimer = 0.0f;
                const ConnectionStats stats = m_Client->GetStats();
                LogInfo("Client status: client {} on '{}', ping {} ms, quality {} / {}, out {:.1f} KB/s, in {:.1f} KB/s, "
                        "interp {:.0f} ms, {} corrections, {} entities (snapshots {:.1f} KB/s)",
                        m_Client->GetWelcome().Client, m_Client->GetWelcome().ServerName, stats.PingMs,
                        Quality(stats.QualityLocal), Quality(stats.QualityRemote),
                        stats.OutBytesPerSecond / 1024.0f, stats.InBytesPerSecond / 1024.0f,
                        m_Replication ? m_Replication->GetInterpolationDelayMs() : 0.0f,
                        m_Replication ? m_Replication->GetCorrections() : 0,
                        m_Replication ? m_Replication->GetHeldCount() : 0,
                        m_Replication ? m_Replication->GetReceivedBytesPerSecond() / 1024.0f : 0.0f);
            }
        }
    }

    void NetSession::AfterScene(float deltaTime)
    {
        if (m_Replication)
            m_Replication->Update(deltaTime);
    }

    void NetSession::Send()
    {
        if (m_Server)
            m_Server->Flush();
        if (m_Client)
            m_Client->Flush();
    }

    std::string NetSession::Describe() const
    {
        if (m_Server)
            return std::format("{} on port {}, {}/{} clients",
                               m_Config.Role == SessionRole::DedicatedServer ? "dedicated server" : "listen server",
                               m_Server->GetConfig().Port, m_Server->GetClients().size(), m_Server->GetConfig().MaxClients);
        if (!m_Client)
            return "session not running";
        if (m_RetryAt > 0.0)
            return std::format("waiting for the server at {}...", m_Client->GetServerAddress());
        switch (m_Client->GetState())
        {
        case NetClientState::Connecting:
        case NetClientState::Handshaking:
            return std::format("connecting to {}...", m_Client->GetServerAddress());
        case NetClientState::Connected:
            return std::format("client {} on '{}' ({}), ping {} ms",
                               m_Client->GetWelcome().Client, m_Client->GetWelcome().ServerName,
                               m_Client->GetServerAddress(), m_Client->GetStats().PingMs);
        case NetClientState::Disconnected:
            break;
        }
        return std::format("disconnected: {} ({})", ToString(m_Client->GetLastDisconnectReason()), m_Client->GetLastDisconnectText());
    }
}
