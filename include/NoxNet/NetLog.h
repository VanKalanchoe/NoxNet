#pragma once

#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <string_view>

namespace NoxNet
{
    enum class LogLevel : uint8_t
    {
        Info = 0,
        Warn,
        Error
    };

    using LogCallback = std::function<void(LogLevel level, std::string_view message)>;

    void SetLogCallback(LogCallback callback);
    void LogMessage(LogLevel level, std::string_view message);

    template<typename... Args>
    inline void LogInfo(std::format_string<Args...> fmt, Args&&... args)
    {
        LogMessage(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...));
    }

    template<typename... Args>
    inline void LogWarn(std::format_string<Args...> fmt, Args&&... args)
    {
        LogMessage(LogLevel::Warn, std::format(fmt, std::forward<Args>(args)...));
    }

    template<typename... Args>
    inline void LogError(std::format_string<Args...> fmt, Args&&... args)
    {
        LogMessage(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...));
    }

    struct ProfilerCallbacks
    {
        std::function<void(std::string_view name)> OnZoneBegin;
        std::function<void()> OnZoneEnd;
    };

    void SetProfilerCallbacks(ProfilerCallbacks callbacks);
    const ProfilerCallbacks& GetProfilerCallbacks();

    struct ScopedProfileZone
    {
        bool Active = false;
        explicit ScopedProfileZone(std::string_view name)
        {
            const auto& cb = GetProfilerCallbacks();
            if (cb.OnZoneBegin)
            {
                cb.OnZoneBegin(name);
                Active = true;
            }
        }
        ~ScopedProfileZone()
        {
            if (Active)
            {
                const auto& cb = GetProfilerCallbacks();
                if (cb.OnZoneEnd)
                    cb.OnZoneEnd();
            }
        }
    };

    // Optional NoxTasks hook for high-player-count servers:
    // Parallelizes per-client relevancy filtering and delta-snapshot bitpacking across worker threads
    // (defaults to a single-threaded for-loop when unset).
    using ParallelForCallback = std::function<void(uint32_t count, const std::function<void(uint32_t index)>& body)>;
    void SetParallelForCallback(ParallelForCallback callback);
    void ParallelFor(uint32_t count, const std::function<void(uint32_t index)>& body);
}

namespace Nox::Net
{
    using namespace NoxNet;
}
