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

enum Insta360PixelFormat : int
{
    INSTA360_FMT_RGBA = 0,
    INSTA360_FMT_NV12 = 1
};

enum Insta360ColorSpace : int
{
    INSTA360_CS_BT709 = 0,
    INSTA360_CS_BT601 = 1,
    INSTA360_CS_BT2020 = 2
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

// Internal decoded frame buffer supporting:
// 1. GPU NV12 frames (isGpuFrame == true; holds the source until the Unity copy completes)
// 2. CPU-staged NV12 frames (yData R8 + uvData R8G8, unflipped; flipped & converted in GPU shader)
// 3. Legacy RGBA frames (rgbaData, vertically flipped for Unity Texture2D)
struct DecodedFrameBuffer
{
    std::vector<uint8_t> rgbaData;  // Used when !isGpuFrame && format == INSTA360_FMT_RGBA
    std::vector<uint8_t> yData;     // Used when !isGpuFrame && format == INSTA360_FMT_NV12
    std::vector<uint8_t> uvData;    // Used when !isGpuFrame && format == INSTA360_FMT_NV12
    int width = 0;
    int height = 0;
    int stride = 0;       // RGBA bytes per row (width * 4)
    int yStride = 0;      // NV12 Y bytes per row (width)
    int uvStride = 0;     // NV12 UV bytes per row (uvWidth * 2)
    int uvWidth = 0;      // (width + 1) / 2
    int uvHeight = 0;     // (height + 1) / 2
    int format = INSTA360_FMT_RGBA;     // Insta360PixelFormat
    int colorSpace = INSTA360_CS_BT709; // Insta360ColorSpace
    int fullRange = 0;                  // 0 = limited (MPEG), 1 = full (JPEG)
    int64_t timestampMs = 0;
    uint64_t frameIndex = 0;

    // GPU source is a D3D12VA NV12 texture or a CUDA-written pair of R8/R8G8 textures.
    bool isGpuFrame = false;
    void* gpuTexture = nullptr;           // ID3D12Resource* (NV12 or Y)
    void* gpuUvTexture = nullptr;         // ID3D12Resource* (UV for separate planes)
    int gpuSubresourceIndex = 0;          // Array slice index in AVD3D12VAFrame
    void* gpuSyncFence = nullptr;         // ID3D12Fence* signaled by source producer
    uint64_t gpuSyncFenceValue = 0;
    std::shared_ptr<void> gpuFrameOwner;
};

// Internal bridge functions between Insta360.cpp (camera/decoder) and RenderingPlugin.cpp / RenderAPI_D3D12.cpp
class BoundedFrameQueue;
BoundedFrameQueue* GetStreamFrameQueue(int streamIndex);
void NotifyFrameRendered(int streamIndex, bool gpu = false);
bool IsStreamRenderCopyDisabled(int streamIndex);
void DisableStreamRenderCopy(int streamIndex);
void ShutdownInsta360Plugin();
void SetSharedD3D12Device(void* d3d12Device);
void* GetSharedD3D12Device();
void ReleaseCompletedRenderUploads(bool retirePending = false);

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

    // Output pixel format, zero-copy control, and color metadata
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetStreamOutputFormat(int format);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamOutputFormat();
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetZeroCopyEnabled(int enabled);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetZeroCopyEnabled();
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API IsZeroCopyActive(int streamIndex);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamColorInfo(int streamIndex, int* outColorSpace, int* outFullRange);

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
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetStreamNV12TexturesFromUnity(int streamIndex, void* yTextureHandle, void* uvTextureHandle, int w, int h);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetTextureFromUnity(void* textureHandle, int w, int h);
    void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetTexture2FromUnity(void* textureHandle, int w, int h);

    // Offline / headless test injection API (no physical camera required)
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartTestStream(int codecType, int preferredBackend);
    int  UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API PushTestVideoPacket(int streamIndex, const uint8_t* data, int size, int64_t timestampMs);
}
