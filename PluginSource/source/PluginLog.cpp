#include "PluginLog.h"

#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <iostream>
#include <mutex>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace
{
std::mutex logMutex;
std::condition_variable logCallbackDoneCv;
Insta360LogCallback logCallback = nullptr;
int activeCallbacks = 0;
int waitingReentrantSetters = 0;
thread_local int callbackDepth = 0;
}

void SetPluginLogCallback(Insta360LogCallback callback)
{
    std::unique_lock<std::mutex> lock(logMutex);
    logCallback = callback;
    if (callbackDepth == 0)
    {
        logCallbackDoneCv.wait(lock, [] { return activeCallbacks == 0; });
    }
    else
    {
        // Reentrant call from inside a log callback: wait for all OTHER non-waiting
        // callback threads to exit while avoiding self- or mutual-reentrant deadlock.
        ++waitingReentrantSetters;
        logCallbackDoneCv.notify_all();
        logCallbackDoneCv.wait(lock, [] {
            return activeCallbacks <= callbackDepth + (waitingReentrantSetters - 1);
        });
        --waitingReentrantSetters;
    }
}

void LogMessage(Insta360LogLevel level, const char* fmt, ...)
{
    char message[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    Insta360LogCallback callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(logMutex);
        callback = logCallback;
        if (callback)
            ++activeCallbacks;
    }
    if (callback)
    {
        struct ActiveGuard
        {
            ~ActiveGuard()
            {
                --callbackDepth;
                {
                    std::lock_guard<std::mutex> lock(logMutex);
                    --activeCallbacks;
                }
                logCallbackDoneCv.notify_all();
            }
        };
        ++callbackDepth;
        ActiveGuard guard;
        callback(level, message);
        return;
    }

#ifdef _WIN32
    OutputDebugStringA(message);
    OutputDebugStringA("\n");
#endif
    if (level >= INSTA360_LOG_WARNING)
        std::cerr << message << '\n';
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetLogCallback(Insta360LogCallback callback)
{
    SetPluginLogCallback(callback);
}
