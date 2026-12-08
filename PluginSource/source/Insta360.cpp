#include "PluginLog.h"
#include "StreamDecoder.h"

#include "camera/camera.h"
#include "camera/device_discovery.h"

#include <array>
#include <cstdio>
#include <string>

namespace
{
bool ValidStream(int streamIndex)
{
    return streamIndex >= 0 && streamIndex < INSTA360_STREAM_COUNT;
}

bool ValidBackend(int backend)
{
    return backend >= INSTA360_HW_AUTO && backend <= INSTA360_HW_SOFTWARE;
}

struct DeviceDescriptors
{
    ins_camera::DeviceDiscovery discovery;
    std::vector<ins_camera::DeviceDescriptor> devices = discovery.GetAvailableDevices();

    ~DeviceDescriptors() { discovery.FreeDeviceDescriptors(std::move(devices)); }
};

class Recording
{
public:
    ~Recording() { CloseFiles(); }

    void SetPath(const char* path)
    {
        std::string newPath = path ? path : "";
        std::lock_guard<std::mutex> lock(mutex_);
        if (path_ != newPath)
        {
            CloseFiles();
            path_ = std::move(newPath);
        }
    }

    void SetEnabled(bool enabled)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = enabled;
        if (!enabled)
            CloseFiles();
    }

    void Write(int streamIndex, Insta360CodecType codec, const uint8_t* data, size_t size)
    {
        if (!enabled_)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || path_.empty() || failed_[streamIndex])
            return;

        auto& file = files_[streamIndex];
        if (!file)
        {
            auto filename = path_ + (streamIndex == INSTA360_STREAM_FRONT ? "01" : "02") +
                (codec == INSTA360_CODEC_H265 ? ".h265" : ".h264");
            if (fopen_s(&file, filename.c_str(), "wb") != 0)
            {
                failed_[streamIndex] = true;
                return;
            }
        }
        if (std::fwrite(data, 1, size, file) != size)
        {
            std::fclose(file);
            file = nullptr;
            failed_[streamIndex] = true;
        }
    }

private:
    void CloseFiles()
    {
        for (auto& file : files_)
        {
            if (file)
                std::fclose(file);
            file = nullptr;
        }
        failed_.fill(false);
    }

    std::mutex mutex_;
    std::atomic<bool> enabled_{false};
    std::string path_;
    std::array<FILE*, INSTA360_STREAM_COUNT> files_{};
    std::array<bool, INSTA360_STREAM_COUNT> failed_{};
};

std::mutex lifecycleMutex;
std::mutex sharedDeviceMutex;
std::atomic<Insta360StreamState> state{INSTA360_STATE_IDLE};
std::atomic<int> preferredOutputFormat{INSTA360_FMT_RGBA};
std::atomic<void*> sharedD3D12Device{nullptr};
std::atomic<bool> zeroCopyEnabled{true};
std::array<StreamDecoder, INSTA360_STREAM_COUNT> decoders;
Recording recording;
std::shared_ptr<ins_camera::Camera> camera;
std::shared_ptr<ins_camera::StreamDelegate> delegate;
bool cameraStartAttempted = false;
bool testStream = false;
Insta360CodecType testCodec = INSTA360_CODEC_H264;

bool SubmitPacket(int streamIndex, Insta360CodecType codec, const uint8_t* data, size_t size, int64_t timestamp)
{
    if (!ValidStream(streamIndex) || !data || !size)
        return false;
    const bool accepted = decoders[streamIndex].EnqueuePacket(data, size, timestamp);
    try
    {
        recording.Write(streamIndex, codec, data, size);
    }
    catch (const std::bad_alloc&)
    {
        // Keep decoding if recording cannot allocate a filename.
    }
    return accepted;
}

class CameraStreamDelegate final : public ins_camera::StreamDelegate
{
public:
    explicit CameraStreamDelegate(Insta360CodecType codec) : codec_(codec) {}

    void OnAudioData(const uint8_t*, size_t, int64_t) override {}
    void OnGyroData(const std::vector<ins_camera::GyroData>&) override {}
    void OnExposureData(const ins_camera::ExposureData&) override {}

    void OnVideoData(const uint8_t* data, size_t size, int64_t timestamp, uint8_t, int streamIndex) override
    {
        SubmitPacket(streamIndex, codec_, data, size, timestamp);
    }

private:
    const Insta360CodecType codec_;
};

bool StartDecoders(Insta360CodecType codec, Insta360HwBackend backend)
{
    const auto outputFormat = static_cast<Insta360PixelFormat>(preferredOutputFormat.load());
    std::lock_guard<std::mutex> lock(sharedDeviceMutex);
    void* device = zeroCopyEnabled.load() && outputFormat == INSTA360_FMT_NV12 ? GetSharedD3D12Device() : nullptr;
    for (int i = 0; i < INSTA360_STREAM_COUNT; ++i)
    {
        if (!decoders[i].Start(i, codec, backend, true, outputFormat, device))
            return false;
    }
    return true;
}

bool StopLocked()
{
    bool cameraStopped = true;
    state = INSTA360_STATE_STOPPING;
    if (camera)
    {
        if (cameraStartAttempted)
        {
            try { cameraStopped = camera->StopLiveStreaming(); }
            catch (...) { cameraStopped = false; }
        }
        try { camera->Close(); }
        catch (...) { cameraStopped = false; }
        camera.reset();
    }
    cameraStartAttempted = false;
    delegate.reset();
    for (auto& decoder : decoders)
        decoder.Stop();
    ReleaseCompletedRenderUploads(true);
    recording.SetEnabled(false);
    testStream = false;
    state = INSTA360_STATE_IDLE;
    return cameraStopped;
}

const char* StartCamera(const ins_camera::LiveStreamParam& params, Insta360HwBackend backend)
{
    DeviceDescriptors descriptors;
    if (descriptors.devices.empty())
        return "No Insta360 camera found.";

    camera = std::make_shared<ins_camera::Camera>(descriptors.devices.front().info);
    if (!camera->Open())
        return "Could not open the Insta360 camera.";

    const auto codec = camera->GetVideoEncodeType() == ins_camera::VideoEncodeType::H265
        ? INSTA360_CODEC_H265 : INSTA360_CODEC_H264;
    if (!StartDecoders(codec, backend))
        return "Could not initialize both video decoders.";

    delegate = std::make_shared<CameraStreamDelegate>(codec);
    camera->SetStreamDelegate(delegate);
    cameraStartAttempted = true;
    if (!camera->StartLiveStreaming(params))
        return "Could not start the Insta360 camera stream.";
    return nullptr;
}
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartStream()
{
    return StartStreamWithConfig(static_cast<int>(ins_camera::VideoResolution::RES_2880_2880P30),
        80 * 1024 * 1024, 0, 0, INSTA360_HW_AUTO);
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartStreamWithConfig(
    int videoResolution, int videoBitrate, int enableAudio, int usingLrv, int preferredBackend)
{
    if (!ValidBackend(preferredBackend) || videoBitrate <= 0 || state != INSTA360_STATE_IDLE)
        return -1;

    const char* error = nullptr;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);
        if (state != INSTA360_STATE_IDLE)
            return -1;
        state = INSTA360_STATE_STARTING;
        ins_camera::LiveStreamParam params{};
        params.video_resolution = static_cast<ins_camera::VideoResolution>(videoResolution);
        params.video_bitrate = static_cast<uint32_t>(videoBitrate);
        params.enable_audio = enableAudio != 0;
        params.using_lrv = usingLrv != 0;
        params.lrv_video_resulution = ins_camera::VideoResolution::RES_1440_720P30;
        try
        {
            error = StartCamera(params, static_cast<Insta360HwBackend>(preferredBackend));
        }
        catch (...)
        {
            error = "Camera initialization failed.";
        }
        if (error)
            StopLocked();
        else
            state = INSTA360_STATE_STREAMING;
    }
    if (error)
    {
        LogMessage(INSTA360_LOG_ERROR, "%s", error);
        return -1;
    }
    return 0;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartTestStream(int codecType, int preferredBackend)
{
    if ((codecType != INSTA360_CODEC_H264 && codecType != INSTA360_CODEC_H265) ||
        !ValidBackend(preferredBackend) || state != INSTA360_STATE_IDLE)
        return -1;

    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);
        if (state != INSTA360_STATE_IDLE)
            return -1;
        state = INSTA360_STATE_STARTING;
        testCodec = static_cast<Insta360CodecType>(codecType);
        if (StartDecoders(testCodec, static_cast<Insta360HwBackend>(preferredBackend)))
        {
            testStream = true;
            state = INSTA360_STATE_STREAMING;
            return 0;
        }
        StopLocked();
    }
    LogMessage(INSTA360_LOG_ERROR, "Could not initialize both test video decoders.");
    return -1;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API PushTestVideoPacket(
    int streamIndex, const uint8_t* data, int size, int64_t timestampMs)
{
    if (size <= 0)
        return -1;
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    return testStream && SubmitPacket(streamIndex, testCodec, data, static_cast<size_t>(size), timestampMs) ? 0 : -1;
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StopStream()
{
    bool stopped = true;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);
        if (state != INSTA360_STATE_IDLE)
            stopped = StopLocked();
        else
            recording.SetEnabled(false);
    }
    if (!stopped)
        LogMessage(INSTA360_LOG_WARNING, "The camera reported an error during shutdown.");
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetStreamOutputFormat(int format)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    if (state != INSTA360_STATE_IDLE || (format != INSTA360_FMT_RGBA && format != INSTA360_FMT_NV12))
        return -1;
    preferredOutputFormat.store(format);
    return 0;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamOutputFormat()
{
    return preferredOutputFormat.load();
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetZeroCopyEnabled(int enabled)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    if (state != INSTA360_STATE_IDLE)
        return -1;
    zeroCopyEnabled = enabled != 0;
    return 0;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetZeroCopyEnabled()
{
    return zeroCopyEnabled.load() ? 1 : 0;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API IsZeroCopyActive(int streamIndex)
{
    if (!ValidStream(streamIndex))
        return -1;
    return state == INSTA360_STATE_STREAMING && decoders[streamIndex].IsZeroCopyActive() ? 1 : 0;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamColorInfo(
    int streamIndex, int* outColorSpace, int* outFullRange)
{
    if (!ValidStream(streamIndex) || !outColorSpace || !outFullRange)
        return -1;
    return decoders[streamIndex].GetFrameQueue().GetLatestColorInfo(*outColorSpace, *outFullRange) ? 0 : -1;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamState()
{
    return state;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamResolution(
    int streamIndex, int* outWidth, int* outHeight)
{
    if (!ValidStream(streamIndex) || !outWidth || !outHeight)
        return -1;
    return decoders[streamIndex].GetFrameQueue().GetLatestResolution(*outWidth, *outHeight) ? 0 : -1;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetActiveDecoderBackend(int streamIndex)
{
    return ValidStream(streamIndex) ? static_cast<int>(decoders[streamIndex].GetActiveBackend()) : -1;
}

extern "C" int UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetStreamStats(int streamIndex, Insta360StreamStats* outStats)
{
    if (!ValidStream(streamIndex) || !outStats)
        return -1;
    decoders[streamIndex].GetStats(*outStats);
    return 0;
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetVideoFilePath(const char* path)
{
    try { recording.SetPath(path); }
    catch (const std::bad_alloc&) { LogMessage(INSTA360_LOG_ERROR, "Could not allocate the recording path."); }
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StartSaveVideo()
{
    recording.SetEnabled(true);
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API StopSaveVideo()
{
    recording.SetEnabled(false);
}

BoundedFrameQueue* GetStreamFrameQueue(int streamIndex)
{
    return ValidStream(streamIndex) ? &decoders[streamIndex].GetFrameQueue() : nullptr;
}

void SetSharedD3D12Device(void* d3d12Device)
{
    std::lock_guard<std::mutex> lock(sharedDeviceMutex);
    sharedD3D12Device = d3d12Device;
}

void* GetSharedD3D12Device()
{
    return sharedD3D12Device.load();
}

void NotifyFrameRendered(int streamIndex, bool gpu)
{
    if (ValidStream(streamIndex))
        decoders[streamIndex].NotifyFrameRendered(gpu);
}

bool IsStreamRenderCopyDisabled(int streamIndex)
{
    return decoders[streamIndex].IsRenderCopyDisabled();
}

void DisableStreamRenderCopy(int streamIndex)
{
    decoders[streamIndex].DisableRenderCopy();
}

void ShutdownInsta360Plugin()
{
    StopStream();
}
