#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace NoxNet
{
    using NetEntityId = uint64_t;
    using NetId       = uint64_t;
    using WorldVec3   = glm::dvec3;

    // 64-bit FNV-1a hash utilities (replaces NoxCore/Core/Hash.h)
    constexpr uint64_t Fnv1a64Offset = 14695981039346656037ull;
    constexpr uint64_t Fnv1a64Prime  = 1099511628211ull;

    constexpr uint64_t HashBytes64(const uint8_t* data, size_t size, uint64_t seed = Fnv1a64Offset) noexcept
    {
        uint64_t hash = seed;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= static_cast<uint64_t>(data[i]);
            hash *= Fnv1a64Prime;
        }
        return hash;
    }

    constexpr uint64_t HashString64(std::string_view text, uint64_t seed = Fnv1a64Offset) noexcept
    {
        uint64_t hash = seed;
        for (char c : text)
        {
            hash ^= static_cast<uint8_t>(c);
            hash *= Fnv1a64Prime;
        }
        return hash;
    }

    inline uint64_t HashFile64(const std::filesystem::path& path, uint64_t seed = Fnv1a64Offset)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return seed;
        uint64_t hash = seed;
        char buffer[4096];
        while (file.read(buffer, sizeof(buffer)) || file.gcount() > 0)
        {
            const auto count = static_cast<size_t>(file.gcount());
            hash = HashBytes64(reinterpret_cast<const uint8_t*>(buffer), count, hash);
        }
        return hash;
    }

    // Configurable world scale (default: 1 meter = 100 world units / centimeters, matching Unreal / NoxCore defaults)
    inline float& MetersToWorldUnitsScale()
    {
        static float s_Scale = 100.0f;
        return s_Scale;
    }

    inline void SetMetersToWorldUnits(float unitsPerMeter)
    {
        if (unitsPerMeter > 0.0f)
            MetersToWorldUnitsScale() = unitsPerMeter;
    }

    inline float WorldUnitsFromMeters(float meters)
    {
        return meters * MetersToWorldUnitsScale();
    }

    inline float WorldUnitsToMeters(float units)
    {
        return units / MetersToWorldUnitsScale();
    }
}

namespace Nox::Net
{
    using namespace NoxNet;
}
