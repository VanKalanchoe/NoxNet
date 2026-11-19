#pragma once

#include "NoxNet/NetLagCompensation.h"
#include "NoxNet/NetPrediction.h"
#include "NoxNet/NetProtocol.h"
#include "NoxNet/NetRelevancy.h"
#include "NoxNet/NetSnapshot.h"
#include "NoxNet/NetTypes.h"

#include <cstdint>
#include <span>
#include <unordered_set>
#include <vector>

#include <glm/glm.hpp>

namespace NoxNet
{
    // Abstract world bridge allowing any game engine or headless server to connect its entities/components
    // to NoxNet::NetReplication without coupling NoxNet to any specific ECS, scene, or scripting backend.
    struct INetWorldAdapter
    {
        virtual ~INetWorldAdapter() = default;

        // Server: enumerate replicated entities & serialize custom properties into EntityState
        virtual void CollectReplicatedEntities(std::vector<NetEntityId>& outEntities) = 0;
        virtual bool ReadEntityState(NetEntityId id, EntityState& outState, RelevancyEntity& outRelevancy) = 0;

        // Client: spawn/despawn entities and apply incoming snapshot state
        virtual NetEntityId OnClientSpawnEntity(NetEntityId serverId, uint64_t prefabId, const glm::dvec3& pos, ClientId owner) = 0;
        virtual void OnClientDestroyEntity(NetEntityId id) = 0;
        virtual void ApplyEntityState(NetEntityId id, const EntityState& state, const EntityState* baseline) = 0;

        // Prediction & RPC hooks
        virtual void StepPredictedEntity(NetEntityId id, const InputFrame& input, float dt) = 0;
        virtual void OnDeliverRpc(NetEntityId id, uint8_t scriptIdx, uint32_t methodId, std::span<const uint8_t> args) = 0;

        // Optional hooks for streamed levels, lag compensation hitboxes, and server simulation tick
        virtual void CollectStreamedLevels(std::unordered_set<uint64_t>& /*outLevels*/) {}
        virtual void CollectClientLoadedLevels(std::vector<uint64_t>& /*outLevels*/) {}
        virtual void CollectLagCompHitboxes(std::vector<Hitbox>& /*outHitboxes*/) {}
        virtual uint64_t GetCurrentTick() const { return 0; }
        virtual double GetTickInterval() const { return 1.0 / 60.0; }
    };
}

namespace Nox::Net
{
    using namespace NoxNet;
}
