#pragma once

#include "Unity/IUnityInterface.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// ============================================================================
// Shared C ABI / Internal Contracts for Insta360StreamPlugin
// ============================================================================

enum Insta360StreamIndex : int
{
    INSTA360_STREAM_FRONT = 0,
    INSTA360_STREAM_BACK = 1,
    INSTA360_STREAM_COUNT = 2
};

enum Insta360HwBackend : int
{
    INSTA360_HW_AUTO = 0,
    INSTA360_HW_CUDA = 1,
    INSTA360_HW_D3D12VA = 2,
    INSTA360_HW_D3D11VA = 3,
    INSTA360_HW_SOFTWARE = 4
};

enum Insta360StreamState : int
{
    INSTA360_STATE_IDLE = 0,
    INSTA360_STATE_STARTING = 1,
    INSTA360_STATE_STREAMING = 2,
    INSTA360_STATE_STOPPING = 3,
    INSTA360_STATE_ERROR = 4
};

enum Insta360CodecType : int
{
    INSTA360_CODEC_H264 = 0,
    INSTA360_CODEC_H265 = 1
};

enum Insta360LogLevel : int
{
    INSTA360_LOG_DEBUG = 0,
    INSTA360_LOG_INFO = 1,
    INSTA360_LOG_WARNING = 2,
    INSTA360_LOG_ERROR = 3
};

struct Insta360StreamStats
{
    uint64_t packetsReceived;
    uint64_t framesDecoded;
    uint64_t framesRendered;
    uint64_t framesDropped;
    uint64_t packetsDropped;
    int32_t width;
    int32_t height;
    int32_t activeBackend; // Insta360HwBackend
    int32_t queuedFrames;
};

typedef void (UNITY_INTERFACE_API *Insta360LogCallback)(int level, const char* message);

// Internal decoded RGBA frame buffer (top-to-bottom already flipped for Unity Texture2D)
struct DecodedFrameBuffer
{
    std::vector<uint8_t> rgbaData;
    int width = 0;
    int height = 0;
    int stride = 0; // bytes per row (width * 4)
    int64_t timestampMs = 0;
    uint64_t frameIndex = 0;
};

// Internal bridge functions between Insta360.cpp (camera/decoder) and RenderingPlugin.cpp (render thread)
class BoundedFrameQueue;
BoundedFrameQueue* GetStreamFrameQueue(int streamIndex);
void NotifyFrameRendered(int streamIndex);
void ShutdownInsta360Plugin();

// ============================================================================
// Exported C API (Unity C# P/Invoke & Test Harness)
// ============================================================================
extern "C"
{
    // Stream lifecycle
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartStream();
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartStreamWithConfig(
        int videoResolution,
        int videoBitrate,
        int enableAudio,
        int usingLrv,
        int preferredBackend);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StopStream();

    // Diagnostics & dynamic resolution query
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamState();
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamResolution(int streamIndex, int* outWidth, int* outHeight);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetActiveDecoderBackend(int streamIndex);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamStats(int streamIndex, Insta360StreamStats* outStats);

    // Logging
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetLogCallback(Insta360LogCallback callback);

    // Raw stream recording
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetVideoFilePath(const char* path);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartSaveVideo();
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StopSaveVideo();

    // Texture registration (implemented in RenderingPlugin.cpp)
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetStreamTextureFromUnity(int streamIndex, void* textureHandle, int w, int h);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetTextureFromUnity(void* textureHandle, int w, int h);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetTexture2FromUnity(void* textureHandle, int w, int h);

    // Offline / headless test injection API (no physical camera required)
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartTestStream(int codecType, int preferredBackend);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API PushTestVideoPacket(int streamIndex, const uint8_t* data, int size, int64_t timestampMs);
}
