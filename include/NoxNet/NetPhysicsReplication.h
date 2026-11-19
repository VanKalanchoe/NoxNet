#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

// Physics replication (predictive interpolation): a client simulates the server's dynamic rigid bodies itself
// and every tick pulls each one toward the server's state, extrapolated to the client's present by the latency.
namespace NoxNet
{
    struct BodyState
    {
        glm::dvec3 Position{ 0.0 };         // world units
        glm::quat Rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
        glm::vec3 LinearVelocity{ 0.0f };   // world units a second
        glm::vec3 AngularVelocity{ 0.0f };  // radians a second
        bool Sleeping = false;
    };

    struct BodyCorrectionSettings
    {
        double HardSnapDistance = 400.0;        // world units (4 m when 1 m = 100 units): placed, not pulled
        float PositionLerp = 0.05f;             // fraction of position error removed directly each tick
        float LinearVelocityCoefficient = 8.0f; // 1/s: velocity added per unit of position error
        float AngleLerp = 0.1f;                 // fraction of rotation error removed directly each tick
        float AngularVelocityCoefficient = 8.0f;
        double RestDistance = 1.0;              // world units: sleeping body within this distance is left alone
        float RestAngle = 0.02f;                // radians
        double MaxExtrapolation = 0.3;          // seconds the server's state is carried forward at most
    };

    enum class BodyCorrection : unsigned char { Corrected, Snapped, AtRest };

    // The server's state carried forward by `seconds` along its velocities (a body at rest stays).
    BodyState ExtrapolateBody(const BodyState& state, double seconds, double maxSeconds);
    // One tick's pull of the client's body toward the (extrapolated) server state.
    BodyCorrection CorrectBody(BodyState& current, const BodyState& target, float dt, const BodyCorrectionSettings& settings);
}

namespace Nox::Net
{
    using namespace NoxNet;
}
