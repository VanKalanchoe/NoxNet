#include "NoxNet/NetReplication.h"

#include "NoxNet/NetClient.h"
#include "NoxNet/NetQuantize.h"
#include "NoxNet/NetServer.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace NoxNet
{
    NetReplication* NetReplication::s_Current = nullptr;

    namespace
    {
        constexpr double PendingRpcSeconds = 2.0;
        constexpr double RelevantTimeout = 5.0;
        constexpr double MaxRewindSeconds = 1.0;
        constexpr double ViewToleranceSeconds = 0.2;
        constexpr float RelevancyCellMeters = 50.0f;

        glm::dvec3 ExtractPositionOrZero(const EntityState& state)
        {
            if (state.Properties.empty() || state.Properties[0].empty())
                return glm::dvec3(0.0);
            glm::dvec3 pos(0.0);
            const double quantum = static_cast<double>(WorldUnitsFromMeters(0.0001f));
            if (DecodePosition(state.Properties[0], quantum, pos))
                return pos;
            return glm::dvec3(0.0);
        }
    }

    NetReplication::NetReplication(NetServer& server)
        : m_Mode(Mode::Server), m_Server(&server)
    {
        s_Current = this;
        server.OnClientJoined = [this](const NetClientInfo& client) { OnClientJoined(client); };
        server.OnClientLeft = [this](const NetClientInfo& client, DisconnectReason, const std::string&) { OnClientLeft(client); };
        server.OnMessage = [this](const NetClientInfo& client, uint8_t type, NetReader& reader) { OnServerMessage(client, type, reader); };
        // Register any clients that joined before NetReplication was attached.
        for (const NetClientInfo& client : server.GetClients())
            OnClientJoined(client);
    }

    NetReplication::NetReplication(NetClient& client)
        : m_Mode(Mode::Client), m_Client(&client)
    {
        s_Current = this;
        client.OnMessage = [this](uint8_t type, NetReader& reader) { OnClientMessage(type, reader); };
    }

    NetReplication::~NetReplication()
    {
        if (m_Server)
        {
            m_Server->OnClientJoined = nullptr;
            m_Server->OnClientLeft = nullptr;
            m_Server->OnMessage = nullptr;
        }
        if (m_Client)
            m_Client->OnMessage = nullptr;
        if (s_Current == this)
            s_Current = nullptr;
    }

    void NetReplication::SetWorldAdapter(INetWorldAdapter* adapter)
    {
        m_Adapter = adapter;
        m_LastStates.clear();
        m_Owners.clear();
        m_RelevancyEntities.clear();
        m_StreamedLevels.clear();
        for (auto& [_, replication] : m_Clients)
        {
            replication.Sender = SnapshotSender{};
            replication.Relevancy.Clear();
            replication.Relevant.clear();
        }
        m_Receiver.Reset();
        m_World = {};
        m_ServerToLocal.clear();
        m_ReportedLevels.clear();
        m_PendingRpcs.clear();
        m_InputQueues.clear();
        m_ClientInputs.clear();
        m_Hitboxes.Clear();
        m_Clock.Reset();
        m_LastSnapshotTick = 0;
        m_LastHitboxTick = 0;
    }

    ClientId NetReplication::GetLocalClientId() const
    {
        return m_Client ? m_Client->GetWelcome().Client : InvalidClientId;
    }

    float NetReplication::GetInterpolationDelayMs() const
    {
        const double tickInterval = m_Adapter ? m_Adapter->GetTickInterval() : (1.0 / 60.0);
        return static_cast<float>(InterpolationDelayTicks() * tickInterval * 1000.0);
    }

    std::vector<NetReplication::ClientNetStats> NetReplication::GetClientStats() const
    {
        std::vector<ClientNetStats> out;
        out.reserve(m_Clients.size());
        for (const auto& [clientId, replication] : m_Clients)
        {
            out.push_back({
                clientId,
                replication.Relevant.size(),
                replication.Deferred,
                replication.BytesPerSecond,
                replication.Levels.size(),
            });
        }
        return out;
    }

    void NetReplication::TraceFrame(float deltaTime)
    {
        if (m_DebugTrace && deltaTime > 0.1f)
            LogWarn("Net debug: long frame {:.1f} ms", deltaTime * 1000.0f);
    }

    void NetReplication::Update(float deltaTime)
    {
        ScopedProfileZone zone("NoxNet::NetReplication::Update");
        if (!m_Adapter)
            return;

        // Update 1-second rolling stats.
        if (const double now = NetNow(); now - m_StatsSecondStart >= 1.0)
        {
            const float seconds = static_cast<float>(m_StatsSecondStart > 0.0 ? now - m_StatsSecondStart : 1.0);
            m_StatsSecondStart = now;
            m_ReceivedRate = static_cast<float>(m_ReceivedThisSecond) / seconds;
            m_ReceivedThisSecond = 0;
            for (auto& [_, replication] : m_Clients)
            {
                replication.BytesPerSecond = static_cast<float>(replication.BytesThisSecond) / seconds;
                replication.Deferred = replication.DeferredThisSecond;
                replication.BytesThisSecond = 0;
                replication.DeferredThisSecond = 0;
            }
        }

        if (m_Mode == Mode::Client)
        {
            SendInputs();
            ReportLevelVisibility();

            const double now = NetNow();
            for (auto it = m_PendingRpcs.begin(); it != m_PendingRpcs.end();)
            {
                if (DeliverRpc(*it) || now - it->ReceivedAt > PendingRpcSeconds)
                    it = m_PendingRpcs.erase(it);
                else
                    ++it;
            }
            return;
        }

        // Server mode
        RecordHitboxes();
        m_SendAccumulator += deltaTime;
        const float interval = 1.0f / m_SnapshotRate;
        if (m_SendAccumulator < interval)
            return;
        m_SendAccumulator = std::fmod(m_SendAccumulator, interval);
        SendSnapshots();
    }

    void NetReplication::Interpolate()
    {
        if (m_Mode != Mode::Client || !m_Clock.IsValid())
            return;
        // Clock is updated in OnClientMessage when snapshots arrive.
    }

    void NetReplication::OnClientJoined(const NetClientInfo& client)
    {
        m_Clients[client.Id] = ClientReplication{};
    }

    void NetReplication::OnClientLeft(const NetClientInfo& client)
    {
        m_Clients.erase(client.Id);
        for (auto it = m_InputQueues.begin(); it != m_InputQueues.end();)
        {
            if (it->second.Client == client.Id)
                it = m_InputQueues.erase(it);
            else
                ++it;
        }
    }

    void NetReplication::OnServerMessage(const NetClientInfo& client, uint8_t type, NetReader& reader)
    {
        switch (static_cast<MessageType>(type))
        {
        case MessageType::SnapshotAck:
        {
            uint32_t newest = 0;
            uint32_t bits = 0;
            if (ReadSnapshotAck(reader, newest, bits))
            {
                if (auto it = m_Clients.find(client.Id); it != m_Clients.end())
                    it->second.Sender.Acknowledge(newest, bits);
            }
            break;
        }
        case MessageType::Rpc:
            ReceiveRpc(client.Id, reader);
            break;
        case MessageType::Input:
            ReceiveInputs(client.Id, reader);
            break;
        case MessageType::LevelVisibility:
            ReceiveLevelVisibility(client.Id, reader);
            break;
        default:
            break;
        }
    }

    void NetReplication::OnClientMessage(uint8_t type, NetReader& reader)
    {
        switch (static_cast<MessageType>(type))
        {
        case MessageType::Snapshot:
        {
            const size_t bytes = reader.GetRemaining() + 1;
            m_LastSnapshotBytes = bytes;
            m_ReceivedThisSecond += bytes;

            WorldState world;
            uint32_t sequence = 0;
            const SnapshotReceiver::Result result = m_Receiver.Read(reader, world, sequence);
            if (result == SnapshotReceiver::Result::Malformed)
            {
                if (m_Client)
                    m_Client->Disconnect(DisconnectReason::ProtocolError, "malformed snapshot");
                return;
            }
            if (result == SnapshotReceiver::Result::Applied)
            {
                if (m_LastSnapshotTick > 0 && world.Tick > m_LastSnapshotTick)
                {
                    const double spacing = static_cast<double>(world.Tick - m_LastSnapshotTick);
                    m_SnapshotSpacingTicks = m_SnapshotSpacingTicks * 0.85 + spacing * 0.15;
                }
                m_LastSnapshotTick = world.Tick;
                const double tickInterval = m_Adapter ? m_Adapter->GetTickInterval() : (1.0 / 60.0);
                const float tickRate = tickInterval > 0.0 ? static_cast<float>(1.0 / tickInterval) : 60.0f;
                m_Clock.OnSnapshot(world.Tick, NetNow(), tickRate);
                ApplyWorld(world);
                m_World = std::move(world);
            }
            if (m_Client && m_Client->IsConnected())
            {
                NetWriter ack(16);
                m_Receiver.WriteAck(ack);
                m_Client->Send(ack.GetData(), Delivery::Unreliable);
            }
            break;
        }
        case MessageType::Rpc:
            ReceiveRpc(InvalidClientId, reader);
            break;
        default:
            break;
        }
    }

    void NetReplication::BuildWorld(WorldState& world)
    {
        world.Entities.clear();
        m_RelevancyEntities.clear();
        m_StreamedLevels.clear();
        m_Owners.clear();

        if (!m_Adapter)
            return;

        uint64_t tick = m_Adapter->GetCurrentTick();
        if (tick == 0)
            tick = ++m_FallbackTick;
        world.Tick = tick;

        m_Adapter->CollectStreamedLevels(m_StreamedLevels);

        std::vector<NetEntityId> entities;
        m_Adapter->CollectReplicatedEntities(entities);

        std::unordered_map<NetId, EntityStatePtr> nextStates;
        nextStates.reserve(entities.size());
        m_RelevancyEntities.reserve(entities.size());

        for (NetEntityId id : entities)
        {
            EntityState state;
            RelevancyEntity rel;
            rel.Id = id;
            if (!m_Adapter->ReadEntityState(id, state, rel))
                continue;
            rel.Id = id;

            // Reuse previous shared_ptr if unchanged so snapshots share immutable state.
            EntityStatePtr ptr;
            if (auto prev = m_LastStates.find(id); prev != m_LastStates.end() && *prev->second == state)
                ptr = prev->second;
            else
                ptr = std::make_shared<const EntityState>(std::move(state));

            nextStates[id] = ptr;
            world.Entities[id] = ptr;
            m_Owners[id] = ptr->Owner;
            m_RelevancyEntities.push_back(rel);
        }
        m_LastStates = std::move(nextStates);
    }

    void NetReplication::SendSnapshots()
    {
        if (!m_Server || m_Clients.empty())
            return;

        ScopedProfileZone zone("NoxNet::NetReplication::SendSnapshots");

        WorldState world;
        BuildWorld(world);

        const double cellSize = static_cast<double>(WorldUnitsFromMeters(RelevancyCellMeters));
        m_Grid.Build(m_RelevancyEntities, m_StreamedLevels, cellSize);

        // Prepare viewer positions per client from their owned entities.
        for (auto& [_, replication] : m_Clients)
            replication.Viewers.clear();
        for (const RelevancyEntity& entity : m_RelevancyEntities)
        {
            if (entity.Owner != InvalidClientId)
            {
                if (auto it = m_Clients.find(entity.Owner); it != m_Clients.end())
                    it->second.Viewers.push_back(entity.Position);
            }
        }

        // Gather client list for parallel per-client filtering and snapshot encoding.
        struct PerClientWork
        {
            ClientId Id = InvalidClientId;
            ClientReplication* Replication = nullptr;
            NetWriter Packet;
            SnapshotWriteStats Stats;
        };
        std::vector<PerClientWork> work;
        work.reserve(m_Clients.size());
        for (auto& [clientId, replication] : m_Clients)
        {
            PerClientWork item;
            item.Id = clientId;
            item.Replication = &replication;
            work.push_back(std::move(item));
        }

        const double now = NetNow();
        const size_t maxBytesPerSnapshot = static_cast<size_t>(std::max(256.0f, m_ClientRate / m_SnapshotRate));

        ParallelFor(static_cast<uint32_t>(work.size()), [&](uint32_t i)
        {
            PerClientWork& item = work[i];
            ClientReplication& rep = *item.Replication;

            RelevancyViewer viewer;
            viewer.Client = item.Id;
            viewer.Positions = rep.Viewers;
            viewer.Levels = &rep.Levels;

            std::vector<RelevantEntity> relevant;
            rep.Relevancy.Update(m_Grid, viewer, now, RelevantTimeout, relevant);

            WorldState filtered;
            std::unordered_map<NetId, float> priorities;
            FilterWorld(world, m_Grid, relevant, filtered, priorities);

            rep.Relevant.clear();
            rep.Relevant.reserve(filtered.Entities.size());
            for (const auto& [id, _] : filtered.Entities)
                rep.Relevant.insert(id);

            SnapshotLimits limits;
            limits.MaxBytes = maxBytesPerSnapshot;
            limits.Priorities = &priorities;

            rep.Sender.Write(filtered, item.Packet, limits, &item.Stats);
        });

        // Send all encoded snapshots on the calling thread.
        size_t totalBytes = 0;
        for (PerClientWork& item : work)
        {
            const auto data = item.Packet.GetData();
            if (!data.empty())
            {
                m_Server->Send(item.Id, data, Delivery::Unreliable);
                item.Replication->BytesThisSecond += data.size();
                item.Replication->DeferredThisSecond += item.Stats.Deferred;
                totalBytes += data.size();
            }
        }
        m_LastSnapshotBytes = totalBytes;
    }

    void NetReplication::ApplyWorld(const WorldState& world)
    {
        if (!m_Adapter)
            return;

        // Destroy entities that disappeared from the snapshot.
        for (const auto& [id, _] : m_World.Entities)
        {
            if (!world.Entities.contains(id))
            {
                auto localIt = m_ServerToLocal.find(id);
                const NetEntityId localId = localIt != m_ServerToLocal.end() ? localIt->second : id;
                m_Adapter->OnClientDestroyEntity(localId);
                m_ServerToLocal.erase(id);
            }
        }

        // Spawn new entities and apply updated states.
        for (const auto& [id, statePtr] : world.Entities)
        {
            auto prevIt = m_World.Entities.find(id);
            const EntityState* baseline = prevIt != m_World.Entities.end() ? prevIt->second.get() : nullptr;

            NetEntityId localId = id;
            if (!baseline)
            {
                const glm::dvec3 pos = ExtractPositionOrZero(*statePtr);
                localId = m_Adapter->OnClientSpawnEntity(id, statePtr->Prefab, pos, statePtr->Owner);
                if (localId == 0)
                    localId = id;
                m_ServerToLocal[id] = localId;
            }
            else if (auto localIt = m_ServerToLocal.find(id); localIt != m_ServerToLocal.end())
            {
                localId = localIt->second;
            }

            if (!baseline || *baseline != *statePtr)
                m_Adapter->ApplyEntityState(localId, *statePtr, baseline);
        }
    }

    void NetReplication::SendRpc(NetEntityId entity, uint8_t scriptIdx, RpcKind kind, uint32_t methodId, bool reliable,
                                 std::span<const uint8_t> arguments, bool skipOwner)
    {
        NetWriter writer(32 + arguments.size());
        writer.WriteU8(static_cast<uint8_t>(MessageType::Rpc));
        writer.WriteVarU64(entity);
        writer.WriteU8(scriptIdx);
        writer.WriteU8(static_cast<uint8_t>(kind));
        writer.WriteU32(methodId);
        writer.WriteVarU32(static_cast<uint32_t>(arguments.size()));
        writer.WriteBytes(arguments);

        const Delivery delivery = reliable ? Delivery::Reliable : Delivery::Unreliable;

        if (m_Mode == Mode::Client)
        {
            if (kind == RpcKind::Server && m_Client && m_Client->IsConnected())
                m_Client->Send(writer.GetData(), delivery);
            return;
        }

        if (!m_Server)
            return;

        const ClientId owner = m_Owners.contains(entity) ? m_Owners[entity] : InvalidClientId;
        if (kind == RpcKind::Client)
        {
            if (owner != InvalidClientId)
                m_Server->Send(owner, writer.GetData(), delivery);
        }
        else if (kind == RpcKind::Multicast)
        {
            for (const auto& [clientId, rep] : m_Clients)
            {
                if (skipOwner && clientId == owner)
                    continue;
                if (rep.Relevant.empty() || rep.Relevant.contains(entity))
                    m_Server->Send(clientId, writer.GetData(), delivery);
            }
        }
    }

    void NetReplication::ReceiveRpc(ClientId sender, NetReader& reader)
    {
        PendingRpc rpc;
        rpc.Entity = reader.ReadVarU64();
        rpc.Script = reader.ReadU8();
        rpc.Kind = reader.ReadU8();
        rpc.Method = reader.ReadU32();
        const uint32_t argSize = reader.ReadVarU32();
        if (reader.IsFailed() || argSize > 65536 || argSize > reader.GetRemaining())
            return;
        const auto bytes = reader.ReadBytes(argSize);
        if (!reader.IsAtEnd())
            return;
        rpc.Arguments.assign(bytes.begin(), bytes.end());
        rpc.ReceivedAt = NetNow();

        if (m_Mode == Mode::Server)
        {
            if (static_cast<RpcKind>(rpc.Kind) != RpcKind::Server)
                return;
            // Verify ownership if known
            if (auto it = m_Owners.find(rpc.Entity); it != m_Owners.end() && it->second != InvalidClientId && it->second != sender)
                return;
            DeliverRpc(rpc);
            return;
        }

        if (!DeliverRpc(rpc))
            m_PendingRpcs.push_back(std::move(rpc));
    }

    bool NetReplication::DeliverRpc(const PendingRpc& rpc)
    {
        if (!m_Adapter)
            return false;

        NetEntityId target = rpc.Entity;
        if (m_Mode == Mode::Client)
        {
            if (!m_World.Entities.contains(rpc.Entity))
                return false;
            if (auto it = m_ServerToLocal.find(rpc.Entity); it != m_ServerToLocal.end())
                target = it->second;
        }

        m_Adapter->OnDeliverRpc(target, rpc.Script, rpc.Method, rpc.Arguments);
        return true;
    }

    void NetReplication::SubmitInput(NetEntityId entity, const InputFrame& input)
    {
        if (m_Mode != Mode::Client)
            return;
        ClientInputBuffer& buf = m_ClientInputs[entity];
        InputFrame copy = input;
        if (copy.Sequence == 0)
            copy.Sequence = buf.NextSequence++;
        else
            buf.NextSequence = std::max(buf.NextSequence, copy.Sequence + 1);
        buf.Unsent.push_back(copy);
    }

    void NetReplication::SendInputs()
    {
        if (!m_Client || !m_Client->IsConnected() || m_ClientInputs.empty())
            return;

        for (auto& [entity, buf] : m_ClientInputs)
        {
            if (buf.Unsent.empty())
                continue;
            NetWriter writer(64);
            WriteInputs(writer, entity, buf.Unsent);
            m_Client->Send(writer.GetData(), Delivery::Unreliable);
            buf.Unsent.clear();
        }
    }

    void NetReplication::ReceiveInputs(ClientId sender, NetReader& reader)
    {
        NetId entity = 0;
        std::vector<InputFrame> frames;
        if (!ReadInputs(reader, entity, frames))
            return;
        if (auto it = m_Owners.find(entity); it != m_Owners.end() && it->second != InvalidClientId && it->second != sender)
            return;
        ServerInputs& slot = m_InputQueues[entity];
        slot.Client = sender;
        slot.LastInputAt = NetNow();
        slot.Queue.Push(frames);
    }

    void NetReplication::ProcessServerInputs(float dt)
    {
        if (m_Mode != Mode::Server || !m_Adapter)
            return;
        for (auto& [entity, slot] : m_InputQueues)
        {
            const std::vector<InputFrame> frames = slot.Queue.Take(MaxInputsPerTick);
            for (const InputFrame& frame : frames)
                m_Adapter->StepPredictedEntity(entity, frame, dt);
        }
    }

    void NetReplication::ReceiveLevelVisibility(ClientId sender, NetReader& reader)
    {
        const uint32_t count = reader.ReadVarU32();
        if (reader.IsFailed() || count > 4096)
            return;
        std::unordered_set<uint64_t> levels;
        levels.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
            levels.insert(reader.ReadVarU64());
        if (!reader.IsAtEnd())
            return;
        if (auto it = m_Clients.find(sender); it != m_Clients.end())
            it->second.Levels = std::move(levels);
    }

    void NetReplication::ReportLevelVisibility()
    {
        if (!m_Adapter || !m_Client || !m_Client->IsConnected())
            return;
        std::vector<uint64_t> levels;
        m_Adapter->CollectClientLoadedLevels(levels);
        std::sort(levels.begin(), levels.end());
        if (levels == m_ReportedLevels)
            return;
        m_ReportedLevels = std::move(levels);

        NetWriter writer(16 + m_ReportedLevels.size() * 8);
        writer.WriteU8(static_cast<uint8_t>(MessageType::LevelVisibility));
        writer.WriteVarU32(static_cast<uint32_t>(m_ReportedLevels.size()));
        for (uint64_t level : m_ReportedLevels)
            writer.WriteVarU64(level);
        m_Client->Send(writer.GetData(), Delivery::Reliable);
    }

    void NetReplication::RecordHitboxes()
    {
        if (!m_Adapter)
            return;
        const uint64_t tick = m_Adapter->GetCurrentTick();
        if (tick == 0 || tick <= m_LastHitboxTick)
            return;
        std::vector<Hitbox> hitboxes;
        m_Adapter->CollectLagCompHitboxes(hitboxes);
        if (hitboxes.empty())
            return;
        m_LastHitboxTick = tick;
        const double tickInterval = m_Adapter->GetTickInterval();
        const double ticksToKeep = tickInterval > 0.0 ? (MaxRewindSeconds / tickInterval) : 60.0;
        m_Hitboxes.Record(tick, std::move(hitboxes), ticksToKeep);
    }

    double NetReplication::GetViewTick() const
    {
        if (!m_Clock.IsValid())
            return 0.0;
        return std::max(0.0, m_Clock.GetServerTick(NetNow()) - InterpolationDelayTicks());
    }

    bool NetReplication::RaycastLagCompensated(ClientId shooter, double viewTick, const glm::dvec3& origin, const glm::vec3& direction,
                                               float maxDistance, RayCastHitResult& hit, double* rewoundMs)
    {
        if (m_Mode != Mode::Server || !m_Adapter)
            return false;

        const double tickInterval = m_Adapter->GetTickInterval();
        const double serverTick = static_cast<double>(m_Adapter->GetCurrentTick());
        double queryTick = serverTick;

        if (m_LagCompensation && m_Hitboxes.GetNewestTick() > 0)
        {
            double pingSeconds = 0.0;
            if (m_Server)
            {
                if (const NetClientInfo* info = m_Server->FindClient(shooter))
                {
                    const ConnectionStats stats = m_Server->GetStats(info->Id);
                    if (stats.PingMs > 0)
                        pingSeconds = static_cast<double>(stats.PingMs) * 0.001;
                }
            }
            const double expectedDelayTicks = (pingSeconds * 0.5) / tickInterval + InterpolationDelayTicks();
            const double toleranceTicks = ViewToleranceSeconds / tickInterval;
            const double maxRewindTicks = MaxRewindSeconds / tickInterval;
            queryTick = ClampViewTick(viewTick, serverTick, expectedDelayTicks, toleranceTicks, maxRewindTicks);
        }

        if (rewoundMs)
            *rewoundMs = std::max(0.0, (serverTick - queryTick) * tickInterval * 1000.0);

        const glm::dvec3 dirNorm = glm::normalize(glm::dvec3(direction));
        RewoundHit rewound;
        if (!m_Hitboxes.Raycast(queryTick, origin, dirNorm, static_cast<double>(maxDistance), shooter, rewound))
            return false;

        hit.Entity = rewound.Entity;
        hit.Point = rewound.Point;
        hit.Normal = rewound.Normal;
        hit.Distance = static_cast<float>(rewound.Distance);
        return true;
    }
}
