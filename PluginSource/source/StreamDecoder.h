#pragma once

#include "FrameQueue.h"

#include <condition_variable>
#include <thread>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

class CudaD3D12Transfer;

class StreamDecoder
{
public:
    ~StreamDecoder();

    bool Start(int streamIndex, Insta360CodecType codec, Insta360HwBackend preferredBackend,
        bool allowFallback = true, Insta360PixelFormat outputFormat = INSTA360_FMT_RGBA,
        void* sharedD3D12Device = nullptr);
    bool EnqueuePacket(const uint8_t* data, size_t size, int64_t timestampMs);
    bool Flush(int timeoutMs = 2000);
    void Stop();

    Insta360HwBackend GetActiveBackend() const { return activeBackend_; }
    bool IsZeroCopyActive() const { return !renderCopyFailed_.load() && zeroCopyActive_.load(); }
    BoundedFrameQueue& GetFrameQueue() { return frames_; }
    void GetStats(Insta360StreamStats& stats) const;
    Insta360StreamStats GetStats() const;
    void NotifyFrameRendered(bool gpu = false) { ++framesRendered_; zeroCopyActive_ = gpu; }
    bool IsRenderCopyDisabled() const { return renderCopyFailed_.load(); }
    void DisableRenderCopy() { renderCopyFailed_ = true; zeroCopyActive_ = false; }

private:
    struct Work
    {
        std::shared_ptr<AVPacket> packet;
        uint64_t flushId = 0;
    };

    enum class DecodeOutcome
    {
        Ok,
        BitstreamError,
        HardwareFailure
    };

    static AVPixelFormat SelectFormat(AVCodecContext* context, const AVPixelFormat* formats);
    bool OpenNextBackend();
    bool OpenBackend(Insta360HwBackend backend);
    void FreeResources();
    void StopLocked();
    void Run();
    DecodeOutcome Process(const AVPacket* packet);
    DecodeOutcome Decode(const AVPacket* packet);
    int ReceiveFrames();
    bool PublishFrame();
    bool ShouldRetryBackend() const;

    static constexpr size_t maxPackets = 60;
    static constexpr size_t maxReplayPackets = 8;
    mutable std::mutex lifecycleMutex_;
    std::mutex workMutex_;
    std::condition_variable workChanged_;
    std::deque<Work> work_;
    std::thread worker_;
    bool running_ = false;
    uint64_t session_ = 0;
    uint64_t flushRequested_ = 0;
    uint64_t flushCompleted_ = 0;

    const AVCodec* codec_ = nullptr;
    AVCodecContext* codecCtx_ = nullptr;
    AVBufferRef* hwDeviceCtx_ = nullptr;
    AVPixelFormat hwPixFmt_ = AV_PIX_FMT_NONE;
    bool hwFormatSelected_ = false;
    bool hwFormatRejected_ = false;
    bool hwRuntimeFailed_ = false;
    AVFrame* frame_ = nullptr;
    AVFrame* swFrame_ = nullptr;
    SwsContext* sws_ = nullptr;
    Insta360PixelFormat outputFormat_ = INSTA360_FMT_RGBA;
    void* sharedD3D12Device_ = nullptr;
    bool usingSharedD3D12Device_ = false;
    std::shared_ptr<CudaD3D12Transfer> cudaTransfer_;
    std::atomic<bool> renderCopyFailed_{false};
    std::atomic<bool> zeroCopyActive_{false};
    Insta360HwBackend backendOrder_[4]{};
    size_t backendCount_ = 0;
    size_t backendCursor_ = 0;
    Insta360HwBackend openedBackend_ = INSTA360_HW_SOFTWARE;
    std::atomic<Insta360HwBackend> activeBackend_{INSTA360_HW_AUTO};
    std::vector<std::shared_ptr<AVPacket>> replay_;

    BoundedFrameQueue frames_;
    std::atomic<uint64_t> producedAtStart_{0};
    std::atomic<uint64_t> droppedAtStart_{0};
    std::atomic<uint64_t> packetsReceived_{0};
    std::atomic<uint64_t> packetsDropped_{0};
    std::atomic<uint64_t> framesRendered_{0};
};
