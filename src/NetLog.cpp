#include "NoxNet/NetLog.h"

#include <cstdio>
#include <mutex>

namespace NoxNet
{
    namespace
    {
        std::mutex g_LogMutex;
        LogCallback g_LogCallback;
        ProfilerCallbacks g_ProfilerCallbacks;
        ParallelForCallback g_ParallelForCallback;
    }

    void SetLogCallback(LogCallback callback)
    {
        std::scoped_lock lock(g_LogMutex);
        g_LogCallback = std::move(callback);
    }

    void LogMessage(LogLevel level, std::string_view message)
    {
        LogCallback cb;
        {
            std::scoped_lock lock(g_LogMutex);
            cb = g_LogCallback;
        }
        if (cb)
        {
            cb(level, message);
            return;
        }

        const char* tag = level == LogLevel::Error ? "ERROR" : level == LogLevel::Warn ? "WARN" : "INFO";
        std::fprintf(stderr, "[NoxNet][%s] %.*s\n", tag, static_cast<int>(message.size()), message.data());
    }

    void SetProfilerCallbacks(ProfilerCallbacks callbacks)
    {
        std::scoped_lock lock(g_LogMutex);
        g_ProfilerCallbacks = std::move(callbacks);
    }

    const ProfilerCallbacks& GetProfilerCallbacks()
    {
        return g_ProfilerCallbacks;
    }

    void SetParallelForCallback(ParallelForCallback callback)
    {
        std::scoped_lock lock(g_LogMutex);
        g_ParallelForCallback = std::move(callback);
    }

    void ParallelFor(uint32_t count, const std::function<void(uint32_t index)>& body)
    {
        if (count == 0)
            return;
        ParallelForCallback cb;
        {
            std::scoped_lock lock(g_LogMutex);
            cb = g_ParallelForCallback;
        }
        if (cb && count > 1)
        {
            cb(count, body);
            return;
        }
        for (uint32_t i = 0; i < count; ++i)
            body(i);
    }
}
