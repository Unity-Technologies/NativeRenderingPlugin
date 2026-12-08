#include <string>
#define NOMINMAX
#include "StreamDecoder.h"
#include "PluginLog.h"
#include <windows.h>
#include <wrl/client.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <initguid.h>
#include <d3d12video.h>
#include "Unity/IUnityGraphics.h"
#include "Unity/IUnityGraphicsD3D12.h"
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <optional>
#include <thread>
#include <vector>

#ifdef INSTA360_CUDA_D3D12
#include <cuda.h>
extern "C" {
#include <libavutil/hwcontext_cuda.h>
}
#endif

namespace fs = std::filesystem;
#include <d3d12sdklayers.h>

using Microsoft::WRL::ComPtr;

#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at " << __LINE__ << ": " #x << std::endl; throw std::runtime_error(std::string("Check failed at line ") + std::to_string(__LINE__) + ": " #x); } } while(false)

using Packet = std::vector<uint8_t>;
using Clip = std::vector<Packet>;
using Frame = std::shared_ptr<DecodedFrameBuffer>;

Clip generateFixture(const fs::path& dir, int width, int height, bool hevc, bool swapColors = false)
{
    const auto name = "test_" + std::to_string(width) + (swapColors ? "_swapped" : "") + (hevc ? ".h265" : ".h264");
    const auto path = dir / name;
    const auto halfSize = std::to_string(width) + "x" + std::to_string(height / 2);
    std::string topColor = (width == 1440) ? "lime" : "red";
    std::string botColor = (width == 1440) ? "red" : "blue";
    if (swapColors) std::swap(topColor, botColor);
    const std::string graph = "color=c=" + topColor + ":s=" + halfSize + "[t];color=c=" +
        botColor + ":s=" + halfSize + "[b];[t][b]vstack";
    const int count = (width == 1440 || hevc) ? 10 : 15;
    const std::string cmd = "ffmpeg -nostdin -loglevel error -y -f lavfi -i \"" + graph + "\" -frames:v " +
        std::to_string(count) +
        " -pix_fmt yuv420p -colorspace bt709 -color_primaries bt709 -color_trc bt709 -preset ultrafast -bf 0 " +
        (hevc ? "-c:v libx265 -x265-params aud=1:log-level=error -f hevc"
              : "-c:v libx264 -x264-params aud=1 -f h264") +
        " \"" + path.string() + "\"";
    CHECK(std::system(cmd.c_str()) == 0);

    std::ifstream input(path, std::ios::binary);
    Packet bytes(std::istreambuf_iterator<char>(input), {});
    Clip packets;
    size_t start = 0;
    for (size_t i = 0; i + 4 < bytes.size();)
    {
        size_t prefix = 0;
        if (bytes[i] == 0 && bytes[i + 1] == 0)
        {
            if (bytes[i + 2] == 1) prefix = 3;
            else if (bytes[i + 2] == 0 && bytes[i + 3] == 1) prefix = 4;
        }
        if (!prefix) { ++i; continue; }
        const int header = bytes[i + prefix];
        const bool isAud = hevc ? (((header >> 1) & 63) == 35) : ((header & 31) == 9);
        if (isAud && i > start)
        {
            packets.emplace_back(bytes.begin() + start, bytes.begin() + i);
            start = i;
        }
        i += prefix + 1;
    }
    packets.emplace_back(bytes.begin() + start, bytes.end());
    CHECK(static_cast<int>(packets.size()) == count);
    return packets;
}

void verifyFlippedRgba(const uint8_t* rgba, int width, int height, int rowPitch)
{
    // Source video had top half RED (1280) or LIME/GREEN (1440), bottom half BLUE (1280) or RED (1440).
    // After vertical flip for Unity Texture2D, row 0..height/2-1 is the bottom color and row height/2..height-1 is the top color.
    const int sampleXs[] = { 16, width / 2, width - 17 };
    const int sampleYs[2][2] = {
        { 16, height / 4 },
        { (height * 3) / 4, height - 17 }
    };
    for (int half = 0; half < 2; ++half)
    {
        const int expectedChannel = (width == 1440) ? half : (half == 0 ? 2 : 0);
        for (int y : sampleYs[half])
        {
            for (int x : sampleXs)
            {
                const uint8_t* p = rgba + static_cast<size_t>(y) * rowPitch + static_cast<size_t>(x) * 4;
                for (int c = 0; c < 3; ++c)
                    CHECK(c == expectedChannel ? p[c] > 180 : p[c] < 60);
                CHECK(p[3] == 255);
            }
        }
    }
}

void queueTest()
{
    BoundedFrameQueue q;
    for (int i = 0; i < 50; ++i)
    {
        q.PushReady(q.AcquireWriteBuffer(8, 4));
        q.Recycle(q.TryPopLatest());
    }
    CHECK(q.GetPoolAllocCount() <= 4);

    for (int i = 1; i <= 5; ++i)
        q.PushReady(q.AcquireWriteBuffer(i, 4));
    CHECK(q.TryPopLatest()->width == 5 && q.GetDroppedCount() == 4);

    int w = 0, h = 0;
    CHECK(q.GetLatestResolution(w, h) && w == 5 && h == 4);
    q.Clear();
    CHECK(!q.GetLatestResolution(w, h));

    std::atomic<bool> done{false};
    std::thread producer([&] {
        for (int i = 0; i < 500; ++i)
            q.PushReady(q.AcquireWriteBuffer(8, 4));
        done = true;
    });
    int consumed = 0;
    while (!done || q.GetQueuedCount())
    {
        if (auto f = q.TryPopLatest())
        {
            ++consumed;
            q.Recycle(std::move(f));
        }
    }
    producer.join();
    CHECK(consumed > 0 && consumed + q.GetDroppedCount() == 504);

    uint64_t generation;
    q.PushReady(q.AcquireWriteBuffer(1, 4));
    auto pending = q.TryPopLatest(&generation);
    q.RetryLatest(std::move(pending), generation);
    pending = q.TryPopLatest(&generation);
    CHECK(pending && pending->width == 1);
    q.PushReady(q.AcquireWriteBuffer(2, 4));
    q.RetryLatest(std::move(pending), generation);
    pending = q.TryPopLatest(&generation);
    CHECK(pending && pending->width == 2 && q.GetQueuedCount() == 0);
    q.Clear();
    q.RetryLatest(std::move(pending), generation);
    CHECK(q.GetQueuedCount() == 0);
}

namespace
{
std::atomic<bool> g_logUnregistered{false};
std::atomic<int> g_logInvokedAfterUnregister{0};
std::atomic<int> g_logTotalCalls{0};

void UNITY_INTERFACE_API logStressCallback(int, const char*)
{
    ++g_logTotalCalls;
    Sleep(1);
    if (g_logUnregistered.load(std::memory_order_acquire))
        ++g_logInvokedAfterUnregister;
}
std::atomic<bool> g_peerEntered{false};
std::atomic<bool> g_peerFinished{false};
std::atomic<bool> g_reentrantSawPeerFinished{false};

void UNITY_INTERFACE_API reentrantLogCallback(int level, const char*)
{
    if (level == INSTA360_LOG_INFO)
    {
        g_peerEntered.store(true, std::memory_order_release);
        Sleep(25);
        g_peerFinished.store(true, std::memory_order_release);
    }
    else if (level == INSTA360_LOG_WARNING)
    {
        SetPluginLogCallback(nullptr);
        g_reentrantSawPeerFinished.store(g_peerFinished.load(std::memory_order_acquire), std::memory_order_release);
    }
}
}

void logCallbackLifetimeTest()
{
    g_logUnregistered = false;
    g_logInvokedAfterUnregister = 0;
    g_logTotalCalls = 0;

    SetPluginLogCallback(logStressCallback);
    std::atomic<bool> stopWriter{false};
    std::thread writer([&] {
        for (int i = 0; !stopWriter.load(std::memory_order_relaxed) && i < 200; ++i)
            LogMessage(INSTA360_LOG_DEBUG, "stress %d", i);
    });
    while (g_logTotalCalls.load() == 0)
        Sleep(1);

    // Must block until any in-flight callback finishes so unregistered is never observed inside cb.
    SetPluginLogCallback(nullptr);
    g_logUnregistered.store(true, std::memory_order_release);
    Sleep(20);
    stopWriter = true;
    writer.join();

    CHECK(g_logTotalCalls.load() > 0);
    CHECK(g_logInvokedAfterUnregister.load() == 0);

    // Reentrant unregistration with a second concurrent callback held in flight:
    // the reentrant unregistering thread must wait for the peer thread to finish its callback.
    g_peerEntered = false;
    g_peerFinished = false;
    g_reentrantSawPeerFinished = false;

    SetPluginLogCallback(reentrantLogCallback);
    std::thread peerThread([] { LogMessage(INSTA360_LOG_INFO, "peer"); });
    while (!g_peerEntered.load(std::memory_order_acquire))
        Sleep(1);
    LogMessage(INSTA360_LOG_WARNING, "reentrant-unregister");
    peerThread.join();
    CHECK(g_peerFinished.load(std::memory_order_acquire));
    CHECK(g_reentrantSawPeerFinished.load(std::memory_order_acquire));
}

bool feedClip(StreamDecoder& decoder, const Clip& packets, int loops = 1)
{
    int time = 0;
    for (int i = 0; i < loops; ++i)
    {
        for (const auto& p : packets)
        {
            if (!decoder.EnqueuePacket(p.data(), p.size(), time++ * 40LL))
                return false;
        }
    }
    return decoder.Flush(15000);
}

bool validBackend(int backend)
{
    return backend >= INSTA360_HW_CUDA && backend <= INSTA360_HW_SOFTWARE;
}

Frame decodeClip(const Clip& clip, int w, Insta360CodecType codec, Insta360HwBackend backend)
{
    StreamDecoder d;
    if (!d.Start(0, codec, backend, backend == INSTA360_HW_AUTO))
    {
        if (backend == INSTA360_HW_D3D12VA || backend == INSTA360_HW_D3D11VA)
        {
            std::cout << "[UNAVAILABLE] backend " << backend << " initialization\n";
            return {};
        }
        throw std::runtime_error("Decoder start failed");
    }
    CHECK(feedClip(d, clip));
    auto f = d.GetFrameQueue().TryPopLatest();
    CHECK(f && validBackend(d.GetActiveBackend()) && (backend == INSTA360_HW_AUTO || backend == d.GetActiveBackend()));
    CHECK(f->width == w && f->height == w && f->stride == w * 4 && f->rgbaData.size() == static_cast<size_t>(w) * w * 4);
    verifyFlippedRgba(f->rgbaData.data(), f->width, f->height, f->stride);
    return f;
}

void verifyUnflippedNv12(const uint8_t* yPlane, int yPitch, const uint8_t* uvPlane, int uvPitch,
    int width, int height, int colorSpace, int fullRange)
{
    const double matrices[][4] = {
        {1.5748, 0.187324, 0.468124, 1.8556},
        {1.402, 0.344136, 0.714136, 1.772},
        {1.4746, 0.164553, 0.571353, 1.8814}
    };
    CHECK(colorSpace >= 0 && colorSpace <= 2);
    const auto& m = matrices[colorSpace];
    for (int y : {16, height / 4, height * 3 / 4, height - 17})
    {
        const int sampleY = height - 1 - y;
        const int channel = width == 1440 ? int(y >= height / 2) : (y < height / 2 ? 2 : 0);
        for (int x : {16, width / 2, width - 17})
        {
            double luma = yPlane[sampleY * yPitch + x];
            const auto uv = uvPlane + sampleY / 2 * uvPitch + x / 2 * 2;
            double u = uv[0] - 128, v = uv[1] - 128;
            if (!fullRange)
            {
                luma = (luma - 16) * 255 / 219;
                u *= 255.0 / 224;
                v *= 255.0 / 224;
            }
            const double rgb[] = {luma + m[0]*v, luma - m[1]*u - m[2]*v, luma + m[3]*u};
            for (int c = 0; c < 3; ++c)
                CHECK(c == channel ? rgb[c] > 180 : rgb[c] < 60);
        }
    }
}

double decodeFormat(const Clip& clip, int w, Insta360CodecType codec, Insta360HwBackend backend,
    Insta360PixelFormat format = INSTA360_FMT_NV12)
{
    StreamDecoder decoder;
    if (!decoder.Start(0, codec, backend, backend == INSTA360_HW_AUTO, format))
    {
        if (backend == INSTA360_HW_D3D12VA || backend == INSTA360_HW_D3D11VA)
        {
            std::cout << "[UNAVAILABLE] backend " << backend << " initialization (NV12)\n";
            return 0.0;
        }
        throw std::runtime_error("Decoder start failed");
    }
    auto start = std::chrono::steady_clock::now();
    CHECK(feedClip(decoder, clip));
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    auto& queue = decoder.GetFrameQueue();
    auto f = queue.TryPopLatest();
    CHECK(f && f->format == format && f->width == w && f->height == w);
    CHECK(validBackend(decoder.GetActiveBackend()) && (backend == INSTA360_HW_AUTO || decoder.GetActiveBackend() == backend));
    if (format == INSTA360_FMT_NV12)
    {
        int cs = -1, full = -1;
        CHECK(queue.GetLatestColorInfo(cs, full) && cs == INSTA360_CS_BT709 && full == 0);
        CHECK(f->yStride == w && f->uvStride == w);
        CHECK(f->yData.size() == size_t(w)*w && f->uvData.size() == size_t(w)*w/2);
        verifyUnflippedNv12(f->yData.data(), w, f->uvData.data(), w, w, w, cs, full);
    }
    return ms;
}

void preIdrInvalidDataDoesNotDemoteHwTest(const Clip& avc)
{
    // Regression test for REV-1 Defect #2:
    // Pre-IDR malformed/non-keyframe packets returning AVERROR_INVALIDDATA must NOT exhaust HW backends.
    StreamDecoder baseline;
    CHECK(baseline.Start(0, INSTA360_CODEC_H264, INSTA360_HW_AUTO));
    CHECK(feedClip(baseline, avc));
    const auto baselineBackend = baseline.GetActiveBackend();
    baseline.Stop();

    StreamDecoder d;
    CHECK(d.Start(0, INSTA360_CODEC_H264, INSTA360_HW_AUTO));
    const uint8_t garbage[] = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA };
    for (int i = 0; i < 6; ++i)
        CHECK(d.EnqueuePacket(garbage, sizeof(garbage), i * 10LL));
    CHECK(feedClip(d, avc));

    auto f = d.GetFrameQueue().TryPopLatest();
    CHECK(f && f->width == 1280 && f->height == 1280);
    verifyFlippedRgba(f->rgbaData.data(), f->width, f->height, f->stride);
    CHECK(d.GetActiveBackend() == baselineBackend);

    // Regression test for REV-2 Finding #2:
    // Standalone SPS/PPS header packet split from IDR must be preserved across HW decode/replay.
    const auto& firstAu = avc.front();
    Packet headerPkt, idrPkt;
    for (size_t i = 0; i + 4 < firstAu.size();)
    {
        size_t prefix = 0;
        if (firstAu[i] == 0 && firstAu[i + 1] == 0)
        {
            if (firstAu[i + 2] == 1) prefix = 3;
            else if (firstAu[i + 2] == 0 && firstAu[i + 3] == 1) prefix = 4;
        }
        if (!prefix) { ++i; continue; }
        size_t next = i + prefix + 1;
        while (next + 3 < firstAu.size() &&
               !(firstAu[next] == 0 && firstAu[next + 1] == 0 &&
                 (firstAu[next + 2] == 1 || (next + 4 < firstAu.size() && firstAu[next + 2] == 0 && firstAu[next + 3] == 1))))
            ++next;
        if (next + 3 >= firstAu.size()) next = firstAu.size();
        const int nalType = firstAu[i + prefix] & 0x1F;
        auto& target = (nalType == 7 || nalType == 8) ? headerPkt : idrPkt;
        target.insert(target.end(), firstAu.begin() + i, firstAu.begin() + next);
        i = next;
    }
    CHECK(!headerPkt.empty() && !idrPkt.empty());

    StreamDecoder splitDec;
    CHECK(splitDec.Start(0, INSTA360_CODEC_H264, INSTA360_HW_AUTO));
    CHECK(splitDec.EnqueuePacket(headerPkt.data(), headerPkt.size(), 0));
    CHECK(splitDec.EnqueuePacket(idrPkt.data(), idrPkt.size(), 40));
    for (size_t k = 1; k < avc.size(); ++k)
        CHECK(splitDec.EnqueuePacket(avc[k].data(), avc[k].size(), static_cast<int64_t>(k + 1) * 40));
    CHECK(splitDec.Flush(15000));
    auto sf = splitDec.GetFrameQueue().TryPopLatest();
    CHECK(sf && sf->width == 1280 && sf->height == 1280);
    verifyFlippedRgba(sf->rgbaData.data(), sf->width, sf->height, sf->stride);
}

void dualStreamTest(const Clip& clip)
{
    StreamDecoder a, b;
    CHECK(a.Start(0, INSTA360_CODEC_H264, INSTA360_HW_AUTO) && b.Start(1, INSTA360_CODEC_H264, INSTA360_HW_AUTO));
    bool okA = false;
    std::thread producer([&] { okA = feedClip(a, clip, 2); });
    const bool okB = feedClip(b, clip, 2);
    producer.join();
    CHECK(okA && okB);
    for (auto* d : { &a, &b })
    {
        const auto s = d->GetStats();
        CHECK(s.packetsReceived == 30 && s.packetsDropped == 0 && s.framesDecoded >= 25);
    }
}

// ============================================================================
// Mock Unity D3D12 Host backed by a REAL ID3D12Device / Queue / Fence
// Exercises production UnityPluginLoad -> RenderAPI_D3D12 -> UpdateStreamTexture
// -> BeginModifyTextureForStream -> EndModifyTextureForStream -> GPU Readback!
// ============================================================================
namespace MockUnityD3D12
{
ComPtr<ID3D12InfoQueue> g_infoQueue;
ComPtr<ID3D12Device> g_device;
ComPtr<ID3D12CommandQueue> g_queue;
ComPtr<ID3D12Fence> g_fence;
std::atomic<UINT64> g_fenceValue{0};
std::atomic<unsigned> g_frameFenceCalls{0};
IUnityGraphicsDeviceEventCallback g_eventCb = nullptr;

UnityGfxRenderer UNITY_INTERFACE_API GetRenderer() { return kUnityGfxRendererD3D12; }
void UNITY_INTERFACE_API RegisterDeviceEventCallback(IUnityGraphicsDeviceEventCallback cb) { g_eventCb = cb; }
void UNITY_INTERFACE_API UnregisterDeviceEventCallback(IUnityGraphicsDeviceEventCallback cb)
{
    if (g_eventCb == cb) g_eventCb = nullptr;
}
int UNITY_INTERFACE_API ReserveEventIDRange(int) { return 0; }

ID3D12Device* UNITY_INTERFACE_API GetDevice() { return g_device.Get(); }
IDXGISwapChain* UNITY_INTERFACE_API GetSwapChain() { return nullptr; }
UINT32 UNITY_INTERFACE_API GetSyncInterval() { return 0; }
UINT UNITY_INTERFACE_API GetPresentFlags() { return 0; }
ID3D12Fence* UNITY_INTERFACE_API GetFrameFence() { ++g_frameFenceCalls; return g_fence.Get(); }
UINT64 UNITY_INTERFACE_API GetNextFrameFenceValue() { return g_fenceValue.load() + 1; }
UINT64 UNITY_INTERFACE_API ExecuteCommandList(ID3D12GraphicsCommandList* cmdList, int, UnityGraphicsD3D12ResourceState*)
{
    ID3D12CommandList* lists[] = { cmdList };
    g_queue->ExecuteCommandLists(1, lists);
    const UINT64 nextVal = ++g_fenceValue;
    g_queue->Signal(g_fence.Get(), nextVal);
    return nextVal;
}
void UNITY_INTERFACE_API SetPhysicalVideoMemoryControlValues(const UnityGraphicsD3D12PhysicalVideoMemoryControlValues*) {}
ID3D12CommandQueue* UNITY_INTERFACE_API GetCommandQueue() { return g_queue.Get(); }
ID3D12Resource* UNITY_INTERFACE_API TextureFromRenderBuffer(UnityRenderBuffer) { return nullptr; }
ID3D12Resource* UNITY_INTERFACE_API TextureFromNativeTexture(UnityTextureID) { return nullptr; }
void UNITY_INTERFACE_API ConfigureEvent(int, const UnityD3D12PluginEventConfig*) {}
bool UNITY_INTERFACE_API CommandRecordingState(UnityGraphicsD3D12RecordingState*) { return false; }

bool HasSeparateDecodeOutput(int width, int height, Insta360CodecType codec)
{
    ComPtr<ID3D12VideoDevice> video;
    if (FAILED(g_device.As(&video))) return false;
    D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT support{};
    support.Configuration.DecodeProfile = codec == INSTA360_CODEC_H264
        ? D3D12_VIDEO_DECODE_PROFILE_H264 : D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN;
    support.Width = width;
    support.Height = height;
    support.DecodeFormat = DXGI_FORMAT_NV12;
    support.FrameRate = {codec == INSTA360_CODEC_H264 ? 0u : 25u, 1};
    return SUCCEEDED(video->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &support, sizeof(support))) &&
        (support.SupportFlags & D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED) &&
        support.DecodeTier >= D3D12_VIDEO_DECODE_TIER_2 &&
        (support.ConfigurationFlags & D3D12_VIDEO_DECODE_CONFIGURATION_FLAG_REFERENCE_ONLY_ALLOCATIONS_REQUIRED);
}

#ifdef INSTA360_CUDA_D3D12
bool HasMatchingCudaDevice(const AVBufferRef* deviceRef)
{
    const auto driver = GetModuleHandleW(L"nvcuda.dll");
    if (!driver || g_device->GetNodeCount() != 1) return false;
    const auto push = reinterpret_cast<decltype(&cuCtxPushCurrent)>(GetProcAddress(driver, "cuCtxPushCurrent_v2"));
    const auto pop = reinterpret_cast<decltype(&cuCtxPopCurrent)>(GetProcAddress(driver, "cuCtxPopCurrent_v2"));
    const auto getDevice = reinterpret_cast<decltype(&cuCtxGetDevice)>(GetProcAddress(driver, "cuCtxGetDevice"));
    const auto getLuid = reinterpret_cast<decltype(&cuDeviceGetLuid)>(GetProcAddress(driver, "cuDeviceGetLuid"));
    const auto* cuda = static_cast<const AVCUDADeviceContext*>(
        reinterpret_cast<const AVHWDeviceContext*>(deviceRef->data)->hwctx);
    if (!push || !pop || !getDevice || !getLuid || push(cuda->cuda_ctx) != CUDA_SUCCESS) return false;
    CUdevice gpu = 0;
    LUID luid{};
    UINT nodeMask = 0;
    const bool found = getDevice(&gpu) == CUDA_SUCCESS &&
        getLuid(reinterpret_cast<char*>(&luid), &nodeMask, gpu) == CUDA_SUCCESS;
    CUcontext context = nullptr;
    const bool popped = pop(&context) == CUDA_SUCCESS;
    const auto adapter = g_device->GetAdapterLuid();
    return found && popped && nodeMask == 1 && luid.LowPart == adapter.LowPart && luid.HighPart == adapter.HighPart;
}
#endif

IUnityGraphics g_graphics{};
IUnityGraphicsD3D12v7 g_d3d12{};

IUnityInterface* UNITY_INTERFACE_API GetInterfaceSplit(unsigned long long hi, unsigned long long lo)
{
    const UnityInterfaceGUID guid(hi, lo);
    if (guid == GetUnityInterfaceGUID<IUnityGraphics>()) return &g_graphics;
    if (guid == GetUnityInterfaceGUID<IUnityGraphicsD3D12v7>()) return &g_d3d12;
    return nullptr;
}
IUnityInterface* UNITY_INTERFACE_API GetInterface(UnityInterfaceGUID guid)
{
    return GetInterfaceSplit(guid.m_GUIDHigh, guid.m_GUIDLow);
}
void UNITY_INTERFACE_API RegisterInterface(UnityInterfaceGUID, IUnityInterface*) {}
void UNITY_INTERFACE_API RegisterInterfaceSplit(unsigned long long, unsigned long long, IUnityInterface*) {}

void WaitGpuIdle()
{
    const UINT64 target = ++g_fenceValue;
    CHECK(SUCCEEDED(g_queue->Signal(g_fence.Get(), target)));
    if (g_fence->GetCompletedValue() < target)
    {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(ev != nullptr);
        CHECK(SUCCEEDED(g_fence->SetEventOnCompletion(target, ev)));
        CHECK(WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0);
        CloseHandle(ev);
    }
}

struct QueueGate
{
    ComPtr<ID3D12Fence> fence;

    QueueGate()
    {
        CHECK(SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        CHECK(SUCCEEDED(g_queue->Wait(fence.Get(), 1)));
    }

    ~QueueGate() { fence->Signal(1); }
};

ULONG TextureRefCount(ID3D12Resource* texture)
{
    texture->AddRef();
    return texture->Release();
}

ComPtr<ID3D12Resource> CreateGpuTextureWithFormat(int w, int h, DXGI_FORMAT fmt)
{
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = static_cast<UINT64>(w);
    desc.Height = static_cast<UINT>(h);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> tex;
    CHECK(SUCCEEDED(g_device->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex))));
    return tex;
}

ComPtr<ID3D12Resource> CreateGpuTexture(int w, int h)
{
    return CreateGpuTextureWithFormat(w, h, DXGI_FORMAT_R8G8B8A8_UNORM);
}

std::vector<uint8_t> ReadbackTextureWithFormat(ID3D12Resource* tex, int expectedW, int expectedH, int bytesPerPixel, UINT& outPitch)
{
    WaitGpuIdle();
    const auto texDesc = tex->GetDesc();
    CHECK(texDesc.Width == static_cast<UINT64>(expectedW) && texDesc.Height == static_cast<UINT>(expectedH));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 totalBytes = 0;
    g_device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
    outPitch = fp.Footprint.RowPitch;

    D3D12_HEAP_PROPERTIES rbProps{};
    rbProps.Type = D3D12_HEAP_TYPE_READBACK;
    rbProps.CreationNodeMask = rbProps.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = totalBytes;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.Format = DXGI_FORMAT_UNKNOWN;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    CHECK(SUCCEEDED(g_device->CreateCommittedResource(
        &rbProps, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))));

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
    CHECK(SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));

    D3D12_RESOURCE_BARRIER toSrc{};
    toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSrc.Transition.pResource = tex;
    toSrc.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    toSrc.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toSrc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &toSrc);

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = tex;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = rb.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = fp;
    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    D3D12_RESOURCE_BARRIER toCommon = toSrc;
    toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1, &toCommon);
    CHECK(SUCCEEDED(list->Close()));

    ID3D12CommandList* lists[] = { list.Get() };
    g_queue->ExecuteCommandLists(1, lists);
    WaitGpuIdle();

    void* mapped = nullptr;
    D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
    CHECK(SUCCEEDED(rb->Map(0, &readRange, &mapped)));
    const size_t activeRowBytes = static_cast<size_t>(expectedW) * bytesPerPixel;
    CHECK(totalBytes >= static_cast<UINT64>(expectedH - 1) * outPitch + activeRowBytes);
    std::vector<uint8_t> out(static_cast<size_t>(outPitch) * expectedH, 0);
    for (int y = 0; y < expectedH; ++y)
    {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * outPitch,
            static_cast<const uint8_t*>(mapped) + static_cast<size_t>(y) * outPitch,
            activeRowBytes);
    }
    D3D12_RANGE emptyWriteRange{ 0, 0 };
    rb->Unmap(0, &emptyWriteRange);
    return out;
}

std::vector<uint8_t> ReadbackTexture(ID3D12Resource* tex, int w, int h, UINT& pitch)
{
    return ReadbackTextureWithFormat(tex, w, h, 4, pitch);
}

IUnityInterfaces Init()
{
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i)
    {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_device))))
            break;
        adapter.Reset();
    }
    if (!g_device)
    {
        CHECK(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
        CHECK(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_device))));
    }
    g_device.As(&g_infoQueue);
    std::cout << (g_infoQueue ? "[INFO] D3D12 Debug Layer active" : "[INFO] D3D12 Debug Layer not installed") << std::endl;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(SUCCEEDED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue))));
    g_fenceValue = 0;
    CHECK(SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))));

    g_graphics.GetRenderer = GetRenderer;
    g_graphics.RegisterDeviceEventCallback = RegisterDeviceEventCallback;
    g_graphics.UnregisterDeviceEventCallback = UnregisterDeviceEventCallback;
    g_graphics.ReserveEventIDRange = ReserveEventIDRange;

    g_d3d12.GetDevice = GetDevice;
    g_d3d12.GetSwapChain = GetSwapChain;
    g_d3d12.GetSyncInterval = GetSyncInterval;
    g_d3d12.GetPresentFlags = GetPresentFlags;
    g_d3d12.GetFrameFence = GetFrameFence;
    g_d3d12.GetNextFrameFenceValue = GetNextFrameFenceValue;
    g_d3d12.ExecuteCommandList = ExecuteCommandList;
    g_d3d12.SetPhysicalVideoMemoryControlValues = SetPhysicalVideoMemoryControlValues;
    g_d3d12.GetCommandQueue = GetCommandQueue;
    g_d3d12.TextureFromRenderBuffer = TextureFromRenderBuffer;
    g_d3d12.TextureFromNativeTexture = TextureFromNativeTexture;
    g_d3d12.ConfigureEvent = ConfigureEvent;
    g_d3d12.CommandRecordingState = CommandRecordingState;

    IUnityInterfaces iface{};
    iface.GetInterface = GetInterface;
    iface.RegisterInterface = RegisterInterface;
    iface.GetInterfaceSplit = GetInterfaceSplit;
    iface.RegisterInterfaceSplit = RegisterInterfaceSplit;
    return iface;
}

void ClearDebugMessages()
{
    if (g_infoQueue)
        g_infoQueue->ClearStoredMessages();
}

void DumpAndCheckDebugMessages(bool failOnError)
{
    if (!g_infoQueue) return;
    int errors = 0;
    const UINT64 count = g_infoQueue->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T size = 0;
        if (FAILED(g_infoQueue->GetMessage(i, nullptr, &size))) break;
        std::vector<char> storage(size);
        auto message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(g_infoQueue->GetMessage(i, message, &size))) break;
        if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
        {
            std::cerr << "[D3D12 SEV=" << message->Severity << " ID=" << message->ID << "] " << message->pDescription << std::endl;
            ++errors;
        }
    }
    g_infoQueue->ClearStoredMessages();
    if (g_device)
    {
        const HRESULT removed = g_device->GetDeviceRemovedReason();
        if (FAILED(removed))
        {
            std::cerr << "[D3D12 DEVICE REMOVED] hr=0x" << std::hex << removed << std::dec << std::endl;
            ++errors;
        }
    }
    if (failOnError)
        CHECK(errors == 0);
}

void CheckZeroDebugErrors()
{
    DumpAndCheckDebugMessages(true);
}

void Shutdown()
{
    if (g_queue && g_fence) WaitGpuIdle();
    g_fence.Reset();
    g_queue.Reset();
    g_infoQueue.Reset();
    g_device.Reset();
    g_eventCb = nullptr;
}
} // namespace MockUnityD3D12

void UNITY_INTERFACE_API pluginLogLine(int, const char* msg)
{
    std::cout << msg << "\n";
}

void pluginEndToEndD3D12Test(const fs::path& dllPath, const fs::path& dir, const Clip& clip1280, const Clip& clip1440, const Clip& hevc1080)
{
    HMODULE dll = LoadLibraryExW(fs::absolute(dllPath).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    CHECK(dll != nullptr);
    struct ModuleGuard { HMODULE h; ~ModuleGuard() { FreeLibrary(h); } } modGuard{dll};

    // Verify all 35 exported symbols declared in RenderingPlugin.def
    std::ifstream def(fs::path(__FILE__).parent_path().parent_path() / "source/RenderingPlugin.def");
    std::string word;
    while (def >> word && word != "EXPORTS") {}
    int exports = 0;
    while (def >> word)
    {
        CHECK(GetProcAddress(dll, word.c_str()) != nullptr);
        ++exports;
    }
    CHECK(exports == 35);

#define LOAD_API(name) auto p##name = reinterpret_cast<decltype(&::name)>(GetProcAddress(dll, #name)); CHECK(p##name != nullptr)
    LOAD_API(SetStreamNV12TexturesFromUnity);
    LOAD_API(SetStreamOutputFormat);
    LOAD_API(SetZeroCopyEnabled);
    LOAD_API(GetZeroCopyEnabled);
    LOAD_API(IsZeroCopyActive);
    CHECK(pGetZeroCopyEnabled() == 1);
    LOAD_API(GetStreamOutputFormat);
    LOAD_API(GetStreamColorInfo);
    LOAD_API(UnityPluginLoad);
    LOAD_API(UnityPluginUnload);
    LOAD_API(SetStreamTextureFromUnity);
    LOAD_API(SetLogCallback);
    LOAD_API(StartTestStream);
    LOAD_API(PushTestVideoPacket);
    LOAD_API(SetVideoFilePath);
    LOAD_API(StartSaveVideo);
    LOAD_API(StopSaveVideo);
    LOAD_API(GetStreamResolution);
    LOAD_API(GetStreamStats);
    LOAD_API(GetActiveDecoderBackend);
    LOAD_API(StopStream);
    LOAD_API(GetStreamState);
#undef LOAD_API
    using GetRenderEventFuncFn = UnityRenderingEvent(UNITY_INTERFACE_API*)();
    auto pGetRenderEventFunc = reinterpret_cast<GetRenderEventFuncFn>(GetProcAddress(dll, "GetRenderEventFunc"));
    CHECK(pGetRenderEventFunc != nullptr);

    IUnityInterfaces unityInterfaces = MockUnityD3D12::Init();
    struct HostGuard {
        decltype(pUnityPluginUnload) unload;
        decltype(pSetLogCallback) setLog;
        ~HostGuard()
        {
            unload();
            setLog(nullptr);
            MockUnityD3D12::Shutdown();
        }
    } hostGuard{pUnityPluginUnload, pSetLogCallback};

    pSetLogCallback(pluginLogLine);
    pUnityPluginLoad(&unityInterfaces);
    UnityRenderingEvent renderEvent = pGetRenderEventFunc();
    CHECK(renderEvent != nullptr);

    // 1. Start test stream (verify idempotent double-start rejection) + recording check
    CHECK(pStartTestStream(INSTA360_CODEC_H264, INSTA360_HW_AUTO) == 0);
    CHECK(pStartTestStream(INSTA360_CODEC_H264, INSTA360_HW_AUTO) == -1);
    const std::string recPrefix = (dir / "record").string();
    pSetVideoFilePath(recPrefix.c_str());
    pStartSaveVideo();

    // 2. Push 1280x1280 frames to both streams, upload through REAL RenderAPI_D3D12 & RenderingPlugin::UpdateStreamTexture
    ComPtr<ID3D12Resource> tex1280[2] = {
        MockUnityD3D12::CreateGpuTexture(1280, 1280),
        MockUnityD3D12::CreateGpuTexture(1280, 1280)
    };
    pSetStreamTextureFromUnity(0, tex1280[0].Get(), 1280, 1280);
    pSetStreamTextureFromUnity(1, tex1280[1].Get(), 1280, 1280);

    int ts = 0;
    for (const auto& pkt : clip1280)
    {
        for (int s = 0; s < 2; ++s)
            CHECK(pPushTestVideoPacket(s, pkt.data(), static_cast<int>(pkt.size()), ts) == 0);
        ts += 40;
    }

    for (int s = 0; s < 2; ++s)
    {
        int w = 0, h = 0;
        for (int attempt = 0; attempt < 500 && pGetStreamResolution(s, &w, &h) != 0; ++attempt)
            Sleep(10);
        CHECK(w == 1280 && h == 1280);
        CHECK(validBackend(pGetActiveDecoderBackend(s)));
    }

    // Invoke real OnRenderEvent(1) to upload decoded frames to D3D12 GPU textures
    renderEvent(1);
    for (int s = 0; s < 2; ++s)
    {
        Insta360StreamStats st{};
        CHECK(pGetStreamStats(s, &st) == 0 && st.framesDecoded > 0 && st.framesRendered >= 1);
        UINT pitch = 0;
        auto pixels = MockUnityD3D12::ReadbackTexture(tex1280[s].Get(), 1280, 1280, pitch);
        CHECK(pitch == 5120);
        verifyFlippedRgba(pixels.data(), 1280, 1280, static_cast<int>(pitch));
    }

    // Verify recording files flushed and closed cleanly upon StopSaveVideo()
    pStopSaveVideo();
    for (const char* suffix : { "01.h264", "02.h264" })
    {
        CHECK(fs::file_size(recPrefix + suffix) > 0);
        CHECK(fs::remove(recPrefix + suffix));
    }

    // Verify double StopStream() idempotency
    pStopStream();
    pStopStream();
    CHECK(pGetStreamState() == INSTA360_STATE_IDLE);

    // 3. Real upload-buffer GROWTH resize (1280x1280 -> 1440x1440, non-256-multiple RowPitch == 5888)
    //    AND dimension-mismatch safety (old 1280x1280 textures registered while 1440x1440 frames arrive)
    CHECK(pStartTestStream(INSTA360_CODEC_H264, INSTA360_HW_AUTO) == 0);
    ts = 0;
    for (const auto& pkt : clip1440)
    {
        for (int s = 0; s < 2; ++s)
            CHECK(pPushTestVideoPacket(s, pkt.data(), static_cast<int>(pkt.size()), ts) == 0);
        ts += 40;
    }
    for (int s = 0; s < 2; ++s)
    {
        int w = 0, h = 0;
        for (int attempt = 0; attempt < 500 && pGetStreamResolution(s, &w, &h) != 0; ++attempt)
            Sleep(10);
        CHECK(w == 1440 && h == 1440);
    }

    // Mismatched 1280x1280 texture handles still bound -> OnRenderEvent(1) must safely recycle with 0 rendered
    renderEvent(1);
    for (int s = 0; s < 2; ++s)
    {
        Insta360StreamStats st{};
        CHECK(pGetStreamStats(s, &st) == 0 && st.framesRendered == 0);
    }

    // Now register 1440x1440 textures (triggering RenderAPI_D3D12::get_upload_resource Release + Recreate growth!)
    ComPtr<ID3D12Resource> tex1440[2] = {
        MockUnityD3D12::CreateGpuTexture(1440, 1440),
        MockUnityD3D12::CreateGpuTexture(1440, 1440)
    };
    pSetStreamTextureFromUnity(0, tex1440[0].Get(), 1440, 1440);
    pSetStreamTextureFromUnity(1, tex1440[1].Get(), 1440, 1440);
    for (const auto& pkt : clip1440)
    {
        for (int s = 0; s < 2; ++s)
            CHECK(pPushTestVideoPacket(s, pkt.data(), static_cast<int>(pkt.size()), ts) == 0);
        ts += 40;
    }
    // Wait until a fresh frame is queued on both streams
    for (int s = 0; s < 2; ++s)
    {
        Insta360StreamStats st{};
        for (int attempt = 0; attempt < 500; ++attempt)
        {
            if (pGetStreamStats(s, &st) == 0 && st.queuedFrames > 0) break;
            Sleep(10);
        }
        CHECK(st.queuedFrames > 0);
    }

    renderEvent(1);
    for (int s = 0; s < 2; ++s)
    {
        Insta360StreamStats st{};
        CHECK(pGetStreamStats(s, &st) == 0 && st.framesRendered >= 1);
        UINT pitch = 0;
        auto pixels = MockUnityD3D12::ReadbackTexture(tex1440[s].Get(), 1440, 1440, pitch);
        CHECK(pitch == 5888); // 1440 * 4 = 5760 -> aligned to 256-byte D3D12 RowPitch = 5888
        verifyFlippedRgba(pixels.data(), 1440, 1440, static_cast<int>(pitch));
    }

    pStopStream();
    // Release larger RGBA upload buffers so 1440 NV12 must grow the 1280 allocation.
    pUnityPluginUnload();
    pUnityPluginLoad(&unityInterfaces);
    CHECK(pSetStreamOutputFormat(INSTA360_FMT_NV12) == 0 && pGetStreamOutputFormat() == INSTA360_FMT_NV12);
    ComPtr<ID3D12Resource> yTex[2], uvTex[2];
    double timing[3]{};
    uint64_t missedRetries = 0;
    for (int mode = 0; mode < 3; ++mode)
    {
        CHECK(pSetStreamOutputFormat(mode ? INSTA360_FMT_NV12 : INSTA360_FMT_RGBA) == 0);
        CHECK(pSetZeroCopyEnabled(mode == 2) == 0);
        CHECK(pStartTestStream(INSTA360_CODEC_H264, INSTA360_HW_AUTO) == 0);
        for (int s = 0; s < 2; ++s)
        {
            if (!mode) pSetStreamTextureFromUnity(s, tex1440[s].Get(), 1440, 1440);
            else
            {
                yTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(1440, 1440, DXGI_FORMAT_R8_UNORM);
                uvTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(720, 720, DXGI_FORMAT_R8G8_UNORM);
                pSetStreamNV12TexturesFromUnity(s, yTex[s].Get(), uvTex[s].Get(), 1440, 1440);
            }
        }
        auto start = std::chrono::steady_clock::now();
        for (const auto& pkt : clip1440)
        {
            for (int s = 0; s < 2; ++s)
                CHECK(pPushTestVideoPacket(s, pkt.data(), static_cast<int>(pkt.size()), ts) == 0);
            ts += 40;
            renderEvent(1);
        }
        for (int s = 0; s < 2; ++s)
        {
            Insta360StreamStats st{};
            for (int attempt = 0; attempt < 500; ++attempt)
            {
                renderEvent(1);
                CHECK(pGetStreamStats(s, &st) == 0);
                if (st.framesRendered) break;
                Sleep(1);
            }
            CHECK(st.framesRendered > 0);
        }
        MockUnityD3D12::WaitGpuIdle();
        timing[mode] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        {
            MockUnityD3D12::QueueGate gate;
            auto pushFrames = [&] {
                Insta360StreamStats old{}, current{};
                CHECK(pGetStreamStats(0, &old) == 0);
                for (const auto& packet : clip1440)
                {
                    CHECK(pPushTestVideoPacket(0, packet.data(), static_cast<int>(packet.size()), ts) == 0);
                    ts += 40;
                }
                for (int attempt = 0; attempt < 500; ++attempt)
                {
                    CHECK(pGetStreamStats(0, &current) == 0);
                    if (current.framesDecoded >= old.framesDecoded + clip1440.size()) break;
                    Sleep(10);
                }
                CHECK(current.framesDecoded >= old.framesDecoded + clip1440.size() && current.queuedFrames > 0);
            };
            pushFrames();
            Insta360StreamStats before{}, first{};
            CHECK(pGetStreamStats(0, &before) == 0);
            for (int attempt = 0; attempt < 500; ++attempt)
            {
                renderEvent(1);
                CHECK(pGetStreamStats(0, &first) == 0);
                if (first.framesRendered > before.framesRendered) break;
                Sleep(1);
            }
            CHECK(first.framesRendered > before.framesRendered &&
                  MockUnityD3D12::g_fence->GetCompletedValue() < MockUnityD3D12::g_fenceValue);
            pushFrames();
            Insta360StreamStats pending{}, retried{};
            CHECK(pGetStreamStats(0, &pending) == 0);
            for (int attempt = 0; attempt < 3; ++attempt)
                renderEvent(1);
            CHECK(pGetStreamStats(0, &retried) == 0 && retried.framesRendered == pending.framesRendered);
            const bool keptFrame = retried.queuedFrames > 0;
            CHECK(SUCCEEDED(gate.fence->Signal(1)));
            MockUnityD3D12::WaitGpuIdle();
            for (int attempt = 0; attempt < 500; ++attempt)
            {
                renderEvent(1);
                CHECK(pGetStreamStats(0, &retried) == 0);
                if (retried.framesRendered != pending.framesRendered) break;
                Sleep(1);
            }
            CHECK(retried.packetsReceived == pending.packetsReceived);
            if (!keptFrame || retried.framesRendered != pending.framesRendered + 1)
            {
                std::cerr << "[FAIL] delayed-fence retry in mode " << mode << std::endl;
                ++missedRetries;
            }
            MockUnityD3D12::WaitGpuIdle();
        }
        pStopStream();
    }
    std::cout << "[TIMING] 1440 end-to-end D3D12: RGBA " << timing[0] << " ms | NV12 CPU " << timing[1]
              << " ms | NV12 with zero-copy requested " << timing[2] << " ms" << std::endl;
    wchar_t requireCudaValue[2]{};
    const bool requireCudaInterop = GetEnvironmentVariableW(L"INSTA360_TEST_REQUIRE_CUDA_D3D12",
        requireCudaValue, 2) == 1 && requireCudaValue[0] == L'1';
    const bool matchingCudaAdapter = [requireCudaInterop] {
#ifndef INSTA360_CUDA_D3D12
        if (!requireCudaInterop) return false;
#endif
        AVBufferRef* cuda = nullptr;
        bool supported = av_hwdevice_ctx_create(&cuda, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) == 0;
#ifdef INSTA360_CUDA_D3D12
        supported = supported && MockUnityD3D12::HasMatchingCudaDevice(cuda);
#endif
        av_buffer_unref(&cuda);
        CHECK(!requireCudaInterop || supported);
        return supported;
    }();
    int cudaRuns = 0;
    Clip swapped1440;
    for (int mode : {0, 2, 1})
    for (int w : {1280, 1440, 1920})
    {
        const int enabled = mode != 0;
        const bool forceCuda = mode == 2;
        if (forceCuda && (!matchingCudaAdapter || w != 1440)) continue;
        if (!enabled && w == 1920) continue;
        if (enabled && w == 1280)
            MockUnityD3D12::ClearDebugMessages(); // Ignore FFmpeg's internal COPY-queue messages from CPU transfer tests
        const int h = w == 1920 ? 1080 : w;
        const auto codec = w == 1920 ? INSTA360_CODEC_H265 : INSTA360_CODEC_H264;
        const bool separateOutput = enabled && MockUnityD3D12::HasSeparateDecodeOutput(w, h, codec);
        if (forceCuda && !separateOutput) continue; // AUTO already covers CUDA on this adapter.
        const bool expectD3D12VA = separateOutput && !forceCuda;
        const bool canTryCuda = enabled && matchingCudaAdapter && !expectD3D12VA;
        const bool mustUseCuda = canTryCuda && requireCudaInterop;
        if (enabled)
            std::cout << "[INFO] " << w << "x" << h << (expectD3D12VA ? " requires D3D12VA zero-copy" :
                !canTryCuda ? " requires CPU staging" : mustUseCuda ? " requires CUDA zero-copy" :
                " attempts CUDA zero-copy with fallback") << std::endl;
        CHECK(pSetZeroCopyEnabled(enabled) == 0 && pGetZeroCopyEnabled() == enabled);
        CHECK(pStartTestStream(codec, forceCuda ? INSTA360_HW_CUDA : INSTA360_HW_AUTO) == 0);
        CHECK(pSetZeroCopyEnabled(0) == -1);
        CHECK(pSetStreamOutputFormat(INSTA360_FMT_RGBA) == -1);
        auto pushAndRender = [&](bool waitForUpload = false) {
            for (const auto& pkt : (w == 1280 ? clip1280 : w == 1440 ? clip1440 : hevc1080))
            {
                for (int s = 0; s < 2; ++s)
                    CHECK(pPushTestVideoPacket(s, pkt.data(), static_cast<int>(pkt.size()), ts) == 0);
                ts += 40;
            }
            uint64_t rendered[2]{};
            for (int s = 0; s < 2; ++s)
            {
                Insta360StreamStats st{};
                for (int attempt = 0; attempt < 500; ++attempt)
                {
                    CHECK(pGetStreamStats(s, &st) == 0);
                    if (st.queuedFrames > 0) break;
                    Sleep(10);
                }
                CHECK(st.queuedFrames > 0);
                rendered[s] = st.framesRendered;
            }
            renderEvent(1);
            if (waitForUpload)
            {
                for (int s = 0; s < 2; ++s)
                {
                    Insta360StreamStats st{};
                    for (int attempt = 0; attempt < 500; ++attempt)
                    {
                        CHECK(pGetStreamStats(s, &st) == 0);
                        if (st.framesRendered > rendered[s]) break;
                        renderEvent(1);
                        Sleep(1);
                    }
                    CHECK(st.framesRendered > rendered[s]);
                }
            }
        };
        if (w == 1280)
        {
            for (int s = 0; s < 2; ++s)
                pSetStreamTextureFromUnity(s, tex1280[s].Get(), w, h);
            pushAndRender();
            for (int s = 0; s < 2; ++s)
            {
                Insta360StreamStats st{};
                CHECK(pGetStreamStats(s, &st) == 0 && st.framesRendered == 0);
            }
        }
        auto verifyPixels = [&](int s) {
            int cs = -1, full = -1;
            CHECK(pGetStreamColorInfo(s, &cs, &full) == 0 && cs == INSTA360_CS_BT709 && full == 0);
            UINT yp = 0, uvp = 0;
            auto y = MockUnityD3D12::ReadbackTextureWithFormat(yTex[s].Get(), w, h, 1, yp);
            auto uv = MockUnityD3D12::ReadbackTextureWithFormat(uvTex[s].Get(), w/2, h/2, 2, uvp);
            CHECK(yp == UINT((w + 255) & ~255) && uvp == yp);
            verifyUnflippedNv12(y.data(), yp, uv.data(), uvp, w, h, cs, full);
        };
        int zeroCopy[2]{};
        int backends[2]{};
        for (int submission = 0; submission < (canTryCuda ? 3 : 1); ++submission)
        {
            for (int s = 0; s < 2; ++s)
            {
                yTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(w, h, DXGI_FORMAT_R8_UNORM);
                uvTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(w/2, h/2, DXGI_FORMAT_R8G8_UNORM);
                pSetStreamNV12TexturesFromUnity(s, yTex[s].Get(), uvTex[s].Get(), w, h);
            }
            std::optional<MockUnityD3D12::QueueGate> gate;
            if (canTryCuda && w == 1440 && submission == 0)
                gate.emplace();
            const UINT64 before = MockUnityD3D12::g_fenceValue;
            pushAndRender(true);
            for (int s = 0; s < 2; ++s)
            {
                Insta360StreamStats st{};
                CHECK(pGetStreamStats(s, &st) == 0 && st.framesRendered >= uint64_t(submission + 1));
                zeroCopy[s] = pIsZeroCopyActive(s);
                backends[s] = pGetActiveDecoderBackend(s);
                if (expectD3D12VA)
                    CHECK(zeroCopy[s] == 1 && backends[s] == INSTA360_HW_D3D12VA);
                else if (mustUseCuda)
                    CHECK(zeroCopy[s] == 1 && backends[s] == INSTA360_HW_CUDA);
                else if (zeroCopy[s] == 1)
                    CHECK(canTryCuda && (backends[s] == INSTA360_HW_CUDA ||
                        (forceCuda && backends[s] == INSTA360_HW_D3D12VA)));
                else
                    CHECK(zeroCopy[s] == 0);
            }
            const int pressuredStream = zeroCopy[0] && backends[0] == INSTA360_HW_CUDA ? 0 : 1;
            const bool checkCudaFence = gate && zeroCopy[pressuredStream] && backends[pressuredStream] == INSTA360_HW_CUDA;
            if (checkCudaFence)
            {
                const UINT64 submitted = MockUnityD3D12::g_fenceValue;
                CHECK(submitted > before && MockUnityD3D12::g_fence->GetCompletedValue() < submitted);
                auto waitDecoded = [&](uint64_t count) {
                    Insta360StreamStats st{};
                    for (int attempt = 0; attempt < 500; ++attempt)
                    {
                        CHECK(pGetStreamStats(pressuredStream, &st) == 0);
                        if (st.framesDecoded == count) break;
                        Sleep(10);
                    }
                    CHECK(st.framesDecoded == count);
                    return st;
                };
                const auto first = waitDecoded(clip1440.size());
                if (swapped1440.empty()) swapped1440 = generateFixture(dir, w, h, false, true);
                for (const auto& packet : swapped1440)
                {
                    CHECK(pPushTestVideoPacket(pressuredStream, packet.data(), static_cast<int>(packet.size()), ts) == 0);
                    ts += 40;
                }
                const auto newer = waitDecoded(first.framesDecoded + swapped1440.size());
                CHECK(newer.queuedFrames > 0 && newer.framesRendered == first.framesRendered);
                CHECK(MockUnityD3D12::g_fence->GetCompletedValue() < submitted);
            }
            if (gate) CHECK(SUCCEEDED(gate->fence->Signal(1)));
            for (int s = 0; s < 2; ++s)
                verifyPixels(s);
            if (checkCudaFence)
            {
                // Consume the swapped fixture before the next submission checks the original colors.
                renderEvent(1);
                Insta360StreamStats st{};
                CHECK(pGetStreamStats(pressuredStream, &st) == 0 && st.queuedFrames == 0);
                MockUnityD3D12::WaitGpuIdle();
                std::cout << "[PASS] CUDA in-flight NV12 pixels survived " << swapped1440.size()
                          << " newer decoded frames" << std::endl;
            }
        }
        if ((zeroCopy[0] && backends[0] == INSTA360_HW_CUDA) || (zeroCopy[1] && backends[1] == INSTA360_HW_CUDA))
            ++cudaRuns;
        if ((zeroCopy[0] || zeroCopy[1]) && w == 1440)
        {
            const int s = zeroCopy[0] ? 0 : 1;
            auto badY = MockUnityD3D12::CreateGpuTextureWithFormat(w, h, DXGI_FORMAT_R8_UINT);
            pSetStreamNV12TexturesFromUnity(s, badY.Get(), uvTex[s].Get(), w, h);
            pushAndRender();
            CHECK(pIsZeroCopyActive(s) == 0 && pIsZeroCopyActive(1 - s) == zeroCopy[1 - s]);
            MockUnityD3D12::WaitGpuIdle();
            Insta360StreamStats before{}, after{};
            CHECK(pGetStreamStats(s, &before) == 0);
            yTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(w, h, DXGI_FORMAT_R8_UNORM);
            uvTex[s] = MockUnityD3D12::CreateGpuTextureWithFormat(w/2, h/2, DXGI_FORMAT_R8G8_UNORM);
            pSetStreamNV12TexturesFromUnity(s, yTex[s].Get(), uvTex[s].Get(), w, h);
            for (int attempt = 0; attempt < 3; ++attempt)
            {
                pushAndRender();
                CHECK(pGetStreamStats(s, &after) == 0);
                if (after.framesRendered > before.framesRendered) break;
            }
            CHECK(after.framesRendered > before.framesRendered);
            CHECK(pIsZeroCopyActive(s) == 0 && pIsZeroCopyActive(1 - s) == zeroCopy[1 - s]);
            CHECK(pGetActiveDecoderBackend(s) == backends[s]);
            verifyPixels(s);
            MockUnityD3D12::WaitGpuIdle();
        }
        if (enabled)
            MockUnityD3D12::CheckZeroDebugErrors();
        else
            MockUnityD3D12::ClearDebugMessages();
        if (enabled && (w == 1440 || w == 1920))
        {
            const bool unload = w == 1920;
            yTex[0] = MockUnityD3D12::CreateGpuTextureWithFormat(w, h, DXGI_FORMAT_R8_UNORM);
            pSetStreamNV12TexturesFromUnity(0, yTex[0].Get(), uvTex[0].Get(), w, h);
            const auto yRef = MockUnityD3D12::TextureRefCount(yTex[0].Get());
            MockUnityD3D12::QueueGate gate;
            const UINT64 before = MockUnityD3D12::g_fenceValue;
            pushAndRender(true);
            const UINT64 submitted = MockUnityD3D12::g_fenceValue;
            CHECK(submitted > before && MockUnityD3D12::g_fence->GetCompletedValue() < submitted);
            auto retainedY = std::move(yTex[0]);
            CHECK(MockUnityD3D12::TextureRefCount(retainedY.Get()) > yRef);
            for (int s = 0; s < 2; ++s)
            {
                pSetStreamNV12TexturesFromUnity(s, nullptr, nullptr, 0, 0);
                yTex[s].Reset();
                uvTex[s].Reset();
            }
            const unsigned fenceCalls = MockUnityD3D12::g_frameFenceCalls;
            auto stop = std::async(std::launch::async, unload ? pUnityPluginUnload : pStopStream);
            const auto stopped = stop.wait_for(unload ? std::chrono::milliseconds(100) : std::chrono::milliseconds(1000));
            const auto refsWhileBlocked = MockUnityD3D12::TextureRefCount(retainedY.Get());
            CHECK(SUCCEEDED(gate.fence->Signal(1)));
            stop.get();
            CHECK(stopped == (unload ? std::future_status::timeout : std::future_status::ready));
            CHECK(refsWhileBlocked > yRef);
            MockUnityD3D12::WaitGpuIdle();
            for (int attempt = 0; attempt < 100 && MockUnityD3D12::TextureRefCount(retainedY.Get()) > yRef; ++attempt)
                Sleep(10);
            CHECK(MockUnityD3D12::TextureRefCount(retainedY.Get()) == yRef);
            CHECK(MockUnityD3D12::g_frameFenceCalls == fenceCalls);
            MockUnityD3D12::CheckZeroDebugErrors();
        }
        else
            pStopStream();
        CHECK(pGetStreamState() == INSTA360_STATE_IDLE);
    }
    MockUnityD3D12::WaitGpuIdle();
    MockUnityD3D12::CheckZeroDebugErrors();
    CHECK(!requireCudaInterop || cudaRuns > 0);
    CHECK(pGetStreamState() == INSTA360_STATE_IDLE);
    CHECK(missedRetries == 0);
}

int main(int argc, char** argv)
{
    const auto root = fs::temp_directory_path() / "insta360_test_fixtures";
    const auto dir = root / std::to_string(GetCurrentProcessId());
    int failures = 0;
    auto runSuite = [&](const char* name, const std::function<void()>& test) {
        try
        {
            test();
            std::cout << "[PASS] " << name << std::endl;
        }
        catch (const std::exception& e)
        {
            ++failures;
            std::cout << "[FAIL] " << name << " - " << e.what() << std::endl;
        }
    };

    runSuite("BoundedFrameQueue", queueTest);
    runSuite("LogCallback synchronized teardown", logCallbackLifetimeTest);

    try
    {
        CHECK(fs::create_directories(dir));
        struct TempGuard {
            fs::path p;
            ~TempGuard()
            {
                std::error_code ec;
                fs::remove_all(p, ec);
                fs::remove(p.parent_path(), ec);
            }
        } tempGuard{dir};

        const auto avc1280 = generateFixture(dir, 1280, 1280, false);
        const auto avc1440 = generateFixture(dir, 1440, 1440, false);
        const auto hevc1080 = generateFixture(dir, 1920, 1080, true);
        const auto hevc1280 = generateFixture(dir, 1280, 1280, true);

        runSuite("Decode backends, codecs and pixels", [&] {
            decodeClip(avc1280, 1280, INSTA360_CODEC_H264, INSTA360_HW_AUTO);
            decodeClip(avc1440, 1440, INSTA360_CODEC_H264, INSTA360_HW_AUTO);
            decodeClip(hevc1280, 1280, INSTA360_CODEC_H265, INSTA360_HW_AUTO);
            for (auto b : { INSTA360_HW_SOFTWARE, INSTA360_HW_D3D11VA, INSTA360_HW_D3D12VA })
                decodeClip(avc1280, 1280, INSTA360_CODEC_H264, b);
        });
        runSuite("NV12 decode, color metadata and shader math equivalence", [&] {
            for (auto backend : {INSTA360_HW_AUTO, INSTA360_HW_D3D12VA, INSTA360_HW_D3D11VA, INSTA360_HW_SOFTWARE})
                decodeFormat(avc1280, 1280, INSTA360_CODEC_H264, backend);
            decodeFormat(hevc1280, 1280, INSTA360_CODEC_H265, INSTA360_HW_AUTO);
            auto rgba = decodeFormat(avc1440, 1440, INSTA360_CODEC_H264, INSTA360_HW_AUTO, INSTA360_FMT_RGBA);
            auto nv12 = decodeFormat(avc1440, 1440, INSTA360_CODEC_H264, INSTA360_HW_AUTO);
            std::cout << "[TIMING] 1440 decode+publish RGBA " << rgba << " ms, NV12 " << nv12 << " ms" << std::endl;
        });
        runSuite("Pre-IDR AVERROR_INVALIDDATA preserves HW backend", [&] {
            preIdrInvalidDataDoesNotDemoteHwTest(avc1280);
        });
        runSuite("Dual streams and zero packet drops", [&] {
            dualStreamTest(avc1280);
        });
        runSuite("Production RenderingPlugin.dll D3D12 end-to-end (1280->1440 pitch, resize, exports, lifecycle)", [&] {
            fs::path dll = fs::path(__FILE__).parent_path().parent_path() / "build/x64/Release/RenderingPlugin.dll";
            if (argc != 1)
            {
                CHECK(argc == 3 && std::string(argv[1]) == "--dll");
                dll = argv[2];
            }
            pluginEndToEndD3D12Test(dll, dir, avc1280, avc1440, hevc1080);
        });
    }
    catch (const std::exception& e)
    {
        std::cerr << "[FAIL] fixtures - " << e.what() << std::endl;
        return 1;
    }
    return failures ? 1 : 0;
}
