#pragma once

#include "NoxNet/INetWorldAdapter.h"
#include "NoxNet/NetAnimation.h"
#include "NoxNet/NetBuffer.h"
#include "NoxNet/NetLagCompensation.h"
#include "NoxNet/NetLog.h"
#include "NoxNet/NetPrediction.h"
#include "NoxNet/NetProtocol.h"
#include "NoxNet/NetRelevancy.h"
#include "NoxNet/NetSnapshot.h"
#include "NoxNet/NetTypes.h"

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <glm/glm.hpp>

namespace NoxNet
{
    class NetServer;
    class NetClient;
    struct NetClientInfo;

    enum class RpcKind : uint8_t { Server = 0, Client = 1, Multicast = 2 };

    struct RayCastHitResult
    {
        NetEntityId Entity = 0;
        glm::dvec3 Point{ 0.0 };
        glm::vec3 Normal{ 0.0f, 1.0f, 0.0f };
        float Distance = 0.0f;
    };

    // Engine-agnostic replication driver bridging NetServer / NetClient to an INetWorldAdapter.
    // Supports per-client spatial relevancy, bandwidth budgeting, delta snapshots, RPC delivery,
    // client input queues, lag-compensated raycasts, and optional parallel per-client snapshot encoding
    // via NoxNet::SetParallelForCallback.
    class NetReplication
    {
    public:
        enum class Mode : uint8_t { Server, Client };

        explicit NetReplication(NetServer& server);
        explicit NetReplication(NetClient& client);
        ~NetReplication();

        NetReplication(const NetReplication&) = delete;
        NetReplication& operator=(const NetReplication&) = delete;

        static NetReplication* Get() { return s_Current; }

        void SetWorldAdapter(INetWorldAdapter* adapter);
        INetWorldAdapter* GetWorldAdapter() const { return m_Adapter; }

        // Server: records hitboxes and sends delta snapshots at SnapshotRate;
        // Client: flushes queued inputs, reports loaded levels, and retries pending RPCs.
        void Update(float deltaTime);

        // Client: advance interpolation clock before rendering.
        void Interpolate();

        Mode GetMode() const { return m_Mode; }
        ClientId GetLocalClientId() const;

        void SetSnapshotRate(float rate) { m_SnapshotRate = rate > 0.0f ? rate : 30.0f; }
        float GetSnapshotRate() const { return m_SnapshotRate; }

        // Server: per-client bandwidth cap for snapshots (bytes/sec, default 100 KB/s).
        void SetClientRate(float bytesPerSecond) { m_ClientRate = bytesPerSecond >= 1000.0f ? bytesPerSecond : 100000.0f; }
        float GetClientRate() const { return m_ClientRate; }

        size_t GetLastSnapshotBytes() const { return m_LastSnapshotBytes; }
        size_t GetReplicatedCount() const { return m_LastStates.size(); }
        size_t GetHeldCount() const { return m_World.Entities.size(); }
        float GetReceivedBytesPerSecond() const { return m_ReceivedRate; }
        size_t GetCorrections() const { return m_Corrections; }
        float GetInterpolationDelayMs() const;

        struct ClientNetStats
        {
            ClientId Client = InvalidClientId;
            size_t Relevant = 0;
            size_t Deferred = 0;
            float BytesPerSecond = 0.0f;
            size_t Levels = 0;
        };
        std::vector<ClientNetStats> GetClientStats() const;

        // Send an RPC on `entity` (ServerRpc: client -> server; ClientRpc: server -> owner; MulticastRpc: server -> relevant clients).
        void SendRpc(NetEntityId entity, uint8_t scriptIdx, RpcKind kind, uint32_t methodId, bool reliable,
                     std::span<const uint8_t> arguments, bool skipOwner = false);

        // Client: queue a predicted input frame for an owned entity to be sent to the server.
        void SubmitInput(NetEntityId entity, const InputFrame& input);

        // Server: step queued client inputs through INetWorldAdapter::StepPredictedEntity for one tick.
        void ProcessServerInputs(float dt);

        // Lag compensation: client's view tick and server's rewound raycast.
        double GetViewTick() const;
        bool RaycastLagCompensated(ClientId shooter, double viewTick, const glm::dvec3& origin, const glm::vec3& direction,
                                   float maxDistance, RayCastHitResult& hit, double* rewoundMs = nullptr);
        void SetLagCompensation(bool enabled) { m_LagCompensation = enabled; }
        bool GetLagCompensation() const { return m_LagCompensation; }

        void SetDebugTrace(bool enabled) { m_DebugTrace = enabled; }
        bool GetDebugTrace() const { return m_DebugTrace; }
        void TraceFrame(float deltaTime);

    private:
        struct ClientReplication
        {
            SnapshotSender Sender;
            ClientRelevancy Relevancy;
            std::unordered_set<uint64_t> Levels;
            std::vector<glm::dvec3> Viewers;
            std::unordered_set<NetId> Relevant;
            size_t Deferred = 0;
            size_t DeferredThisSecond = 0;
            size_t BytesThisSecond = 0;
            float BytesPerSecond = 0.0f;
        };

        struct PendingRpc
        {
            NetId Entity = 0;
            uint8_t Script = 0;
            uint8_t Kind = 0;
            uint32_t Method = 0;
            std::vector<uint8_t> Arguments;
            double ReceivedAt = 0.0;
        };

        struct ServerInputs
        {
            ClientId Client = InvalidClientId;
            InputQueue Queue;
            double LastInputAt = 0.0;
        };

        struct ClientInputBuffer
        {
            std::vector<InputFrame> Unsent;
            uint32_t NextSequence = 1;
        };

        void OnClientJoined(const NetClientInfo& client);
        void OnClientLeft(const NetClientInfo& client);
        void OnServerMessage(const NetClientInfo& client, uint8_t type, NetReader& reader);
        void OnClientMessage(uint8_t type, NetReader& reader);

        void BuildWorld(WorldState& world);
        void SendSnapshots();
        void RecordHitboxes();
        void ReceiveLevelVisibility(ClientId sender, NetReader& reader);
        void ReportLevelVisibility();

        void ApplyWorld(const WorldState& world);
        void ReceiveRpc(ClientId sender, NetReader& reader);
        bool DeliverRpc(const PendingRpc& rpc);

        void ReceiveInputs(ClientId sender, NetReader& reader);
        void SendInputs();

        double InterpolationDelayTicks() const { return 2.0 * m_SnapshotSpacingTicks + 1.0; }

        static NetReplication* s_Current;

        Mode m_Mode;
        NetServer* m_Server = nullptr;
        NetClient* m_Client = nullptr;
        INetWorldAdapter* m_Adapter = nullptr;

        float m_SnapshotRate = 30.0f;
        float m_ClientRate = 100000.0f;
        float m_SendAccumulator = 0.0f;
        size_t m_LastSnapshotBytes = 0;
        double m_StatsSecondStart = 0.0;

        // Server state
        std::unordered_map<ClientId, ClientReplication> m_Clients;
        std::unordered_map<NetId, EntityStatePtr> m_LastStates;
        std::unordered_map<NetId, ClientId> m_Owners;
        std::vector<RelevancyEntity> m_RelevancyEntities;
        std::unordered_set<uint64_t> m_StreamedLevels;
        RelevancyGrid m_Grid;
        LagCompensationHistory m_Hitboxes;
        bool m_LagCompensation = true;
        uint64_t m_LastHitboxTick = 0;
        uint64_t m_FallbackTick = 0;

        // Client state
        SnapshotReceiver m_Receiver;
        WorldState m_World;
        std::unordered_map<NetId, NetEntityId> m_ServerToLocal;
        std::vector<uint64_t> m_ReportedLevels;
        size_t m_ReceivedThisSecond = 0;
        float m_ReceivedRate = 0.0f;
        std::vector<PendingRpc> m_PendingRpcs;

        // Prediction & clock
        std::unordered_map<NetId, ServerInputs> m_InputQueues;
        std::unordered_map<NetId, ClientInputBuffer> m_ClientInputs;
        NetClock m_Clock;
        double m_SnapshotSpacingTicks = 2.0;
        uint64_t m_LastSnapshotTick = 0;
        size_t m_Corrections = 0;

        bool m_DebugTrace = false;
    };
}

namespace Nox::Net
{
    using namespace NoxNet;
}
