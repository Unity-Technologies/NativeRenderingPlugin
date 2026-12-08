#include "StreamDecoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>

extern "C"
{
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

namespace
{
int SwsColorspace(AVColorSpace colorspace)
{
    switch (colorspace)
    {
        case AVCOL_SPC_FCC: return SWS_CS_FCC;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
        case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
        default: return SWS_CS_ITU709;
    }
}

Insta360ColorSpace StreamColorspace(int swsColorspace)
{
    switch (swsColorspace)
    {
        case SWS_CS_FCC:
        case SWS_CS_ITU601:
        case SWS_CS_SMPTE240M: return INSTA360_CS_BT601;
        case SWS_CS_BT2020: return INSTA360_CS_BT2020;
        default: return INSTA360_CS_BT709;
    }
}

bool HasPlane(const AVFrame& frame, int plane, int rowBytes)
{
    const int stride = frame.linesize[plane];
    return frame.data[plane] && (stride >= rowBytes || stride <= -rowBytes);
}

void CopyPlane(uint8_t* dst, const uint8_t* src, int srcStride, int rowBytes, int height)
{
    if (srcStride == rowBytes)
    {
        std::memcpy(dst, src, static_cast<size_t>(rowBytes) * height);
        return;
    }
    for (int row = 0; row < height; ++row)
        std::memcpy(dst + static_cast<size_t>(row) * rowBytes,
            src + static_cast<ptrdiff_t>(row) * srcStride, rowBytes);
}

bool CopyNV12(const AVFrame& source, bool planar, DecodedFrameBuffer& output)
{
    if (!HasPlane(source, 0, output.yStride) ||
        !HasPlane(source, 1, planar ? output.uvWidth : output.uvStride) ||
        (planar && !HasPlane(source, 2, output.uvWidth)))
        return false;

    CopyPlane(output.yData.data(), source.data[0], source.linesize[0], output.yStride, output.height);
    if (!planar)
    {
        CopyPlane(output.uvData.data(), source.data[1], source.linesize[1], output.uvStride, output.uvHeight);
        return true;
    }
    for (int row = 0; row < output.uvHeight; ++row)
    {
        const auto* u = source.data[1] + static_cast<ptrdiff_t>(row) * source.linesize[1];
        const auto* v = source.data[2] + static_cast<ptrdiff_t>(row) * source.linesize[2];
        auto* uv = output.uvData.data() + static_cast<size_t>(row) * output.uvStride;
        for (int x = 0; x < output.uvWidth; ++x)
        {
            uv[2 * x] = u[x];
            uv[2 * x + 1] = v[x];
        }
    }
    return true;
}

bool ContainsParameterSetNal(const uint8_t* data, size_t size, bool isHevc)
{
    if (!data || size < 4)
        return false;
    for (size_t i = 0; i + 3 < size;)
    {
        size_t prefix = 0;
        if (data[i] == 0 && data[i + 1] == 0)
        {
            if (data[i + 2] == 1)
                prefix = 3;
            else if (i + 4 < size && data[i + 2] == 0 && data[i + 3] == 1)
                prefix = 4;
        }
        if (prefix == 0)
        {
            ++i;
            continue;
        }
        const size_t nalPos = i + prefix;
        if (nalPos < size)
        {
            const uint8_t header = data[nalPos];
            if (isHevc)
            {
                const int nalType = (header >> 1) & 0x3F;
                if (nalType == 32 || nalType == 33 || nalType == 34) // VPS / SPS / PPS
                    return true;
            }
            else
            {
                const int nalType = header & 0x1F;
                if (nalType == 7 || nalType == 8) // SPS / PPS
                    return true;
            }
        }
        i = nalPos + 1;
    }
    return false;
}
}

StreamDecoder::~StreamDecoder()
{
    Stop();
}

bool StreamDecoder::Start(int streamIndex, Insta360CodecType codec, Insta360HwBackend preferredBackend,
    bool allowFallback, Insta360PixelFormat outputFormat)
{
    std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
    if (worker_.joinable() || streamIndex < 0 || streamIndex >= INSTA360_STREAM_COUNT ||
        (codec != INSTA360_CODEC_H264 && codec != INSTA360_CODEC_H265) ||
        preferredBackend < INSTA360_HW_AUTO || preferredBackend > INSTA360_HW_SOFTWARE ||
        (outputFormat != INSTA360_FMT_RGBA && outputFormat != INSTA360_FMT_NV12))
        return false;

    outputFormat_ = outputFormat;
    codec_ = avcodec_find_decoder(codec == INSTA360_CODEC_H265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    nextBackend_ = preferredBackend == INSTA360_HW_AUTO ? INSTA360_HW_CUDA : preferredBackend;
    lastBackend_ = preferredBackend == INSTA360_HW_AUTO || allowFallback ? INSTA360_HW_SOFTWARE : nextBackend_;

    producedAtStart_ = frames_.GetProducedCount();
    droppedAtStart_ = frames_.GetDroppedCount();
    packetsReceived_ = packetsDropped_ = framesRendered_ = 0;

    try
    {
        replay_.reserve(maxReplayPackets);
        if (!codec_ || !OpenNextBackend())
            return false;
        {
            std::lock_guard<std::mutex> lock(workMutex_);
            running_ = true;
            ++session_;
        }
        worker_ = std::thread(&StreamDecoder::Run, this);
        return true;
    }
    catch (...)
    {
        StopLocked();
        return false;
    }
}

bool StreamDecoder::OpenNextBackend()
{
    FreeResources();
    while (nextBackend_ <= lastBackend_)
    {
        const auto backend = static_cast<Insta360HwBackend>(nextBackend_++);
        if (OpenBackend(backend))
            return true;
        FreeResources();
    }
    return false;
}

bool StreamDecoder::OpenBackend(Insta360HwBackend backend)
{
    codecCtx_ = avcodec_alloc_context3(codec_);
    frame_ = av_frame_alloc();
    swFrame_ = av_frame_alloc();
    if (!codecCtx_ || !frame_ || !swFrame_)
        return false;

    codecCtx_->pkt_timebase = AVRational{1, 1000};
    // Limit per-stream CPU threads for two simultaneous decoders.
    codecCtx_->thread_count = backend == INSTA360_HW_SOFTWARE ? 2 : 1;
    if (backend != INSTA360_HW_SOFTWARE)
    {
        constexpr AVHWDeviceType deviceTypes[] = {
            AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_D3D12VA, AV_HWDEVICE_TYPE_D3D11VA
        };
        const auto device = deviceTypes[backend - INSTA360_HW_CUDA];
        for (int i = 0; const auto* config = avcodec_get_hw_config(codec_, i); ++i)
        {
            if (config->device_type == device && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
            {
                hwPixFmt_ = config->pix_fmt;
                break;
            }
        }
        if (hwPixFmt_ == AV_PIX_FMT_NONE || av_hwdevice_ctx_create(&hwDeviceCtx_, device, nullptr, nullptr, 0) < 0)
            return false;
        codecCtx_->hw_device_ctx = av_buffer_ref(hwDeviceCtx_);
        if (!codecCtx_->hw_device_ctx)
            return false;
        codecCtx_->opaque = this;
        codecCtx_->get_format = SelectFormat;
    }
    openedBackend_ = backend;
    activeBackend_ = backend;
    return avcodec_open2(codecCtx_, codec_, nullptr) >= 0;
}

AVPixelFormat StreamDecoder::SelectFormat(AVCodecContext* context, const AVPixelFormat* formats)
{
    auto& decoder = *static_cast<StreamDecoder*>(context->opaque);
    for (auto format = formats; *format != AV_PIX_FMT_NONE; ++format)
    {
        if (*format == decoder.hwPixFmt_)
        {
            decoder.hwFormatSelected_ = true;
            decoder.hwFormatRejected_ = false;
            decoder.activeBackend_ = decoder.openedBackend_;
            return *format;
        }
    }
    // Requested HW pixel format was not offered (or rejected during renegotiation).
    // Return AV_PIX_FMT_NONE so Process() falls back cleanly through the backend chain
    // (or fails cleanly when allowFallback == false) rather than trapping in 1-thread SW mode.
    decoder.hwFormatRejected_ = true;
    return AV_PIX_FMT_NONE;
}

bool StreamDecoder::EnqueuePacket(const uint8_t* data, size_t size, int64_t timestampMs)
{
    if (!data || size == 0 || size > (std::numeric_limits<int>::max)() - AV_INPUT_BUFFER_PADDING_SIZE)
        return false;

    try
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        if (!running_)
            return false;
        ++packetsReceived_;
        auto packet = std::shared_ptr<AVPacket>(av_packet_alloc(), [](AVPacket* ptr) { av_packet_free(&ptr); });
        if (!packet || av_new_packet(packet.get(), static_cast<int>(size)) < 0)
        {
            ++packetsDropped_;
            return false;
        }
        std::memcpy(packet->data, data, size);
        packet->pts = timestampMs;
        work_.push_back({std::move(packet), 0});
        const bool flushQueued = flushCompleted_ != flushRequested_ &&
            std::any_of(work_.begin(), work_.end(), [](const Work& item) { return item.flushId != 0; });
        if (work_.size() > maxPackets + (flushQueued ? 1 : 0))
        {
            const auto oldest = std::find_if(work_.begin(), work_.end(), [](const Work& item) {
                return static_cast<bool>(item.packet);
            });
            work_.erase(oldest);
            ++packetsDropped_;
        }
    }
    catch (...)
    {
        ++packetsDropped_;
        return false;
    }
    workChanged_.notify_all();
    return true;
}

bool StreamDecoder::Flush(int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::unique_lock<std::mutex> lock(workMutex_);
    const auto session = session_;
    const auto stopped = [&] { return !running_ || session != session_; };
    if (!workChanged_.wait_until(lock, deadline, [&] { return stopped() || flushRequested_ == flushCompleted_; }) ||
        stopped())
        return false;

    const auto flushId = flushRequested_ + 1;
    work_.push_back({nullptr, flushId});
    flushRequested_ = flushId;
    workChanged_.notify_all();
    return workChanged_.wait_until(lock, deadline, [&] { return stopped() || flushCompleted_ >= flushId; }) &&
        !stopped();
}

void StreamDecoder::Run()
{
    for (;;)
    {
        Work item;
        {
            std::unique_lock<std::mutex> lock(workMutex_);
            workChanged_.wait(lock, [&] { return !running_ || !work_.empty(); });
            if (!running_)
                return;
            item = std::move(work_.front());
            work_.pop_front();
        }
        const bool cachedForReplay = item.packet && frames_.GetProducedCount() == producedAtStart_ &&
            nextBackend_ <= lastBackend_ && replay_.size() < maxReplayPackets;
        if (cachedForReplay)
            replay_.push_back(item.packet);

        const DecodeOutcome outcome = Process(item.packet.get());
        const bool isHevc = codec_ && codec_->id == AV_CODEC_ID_HEVC;
        if (outcome == DecodeOutcome::BitstreamError && cachedForReplay && !replay_.empty() &&
            replay_.back() == item.packet &&
            !ContainsParameterSetNal(item.packet->data, static_cast<size_t>(item.packet->size), isHevc))
            replay_.pop_back();
        if (frames_.GetProducedCount() != producedAtStart_)
            replay_.clear();

        if (item.flushId)
        {
            replay_.clear();
            if (codecCtx_)
                avcodec_flush_buffers(codecCtx_);
            {
                std::lock_guard<std::mutex> lock(workMutex_);
                flushCompleted_ = item.flushId;
            }
            workChanged_.notify_all();
        }
    }
}

StreamDecoder::DecodeOutcome StreamDecoder::Process(const AVPacket* packet)
{
    if (!codecCtx_)
        return DecodeOutcome::BitstreamError;

    const DecodeOutcome initial = Decode(packet);
    if (initial != DecodeOutcome::HardwareFailure || frames_.GetProducedCount() != producedAtStart_ ||
        nextBackend_ > lastBackend_)
        return initial;

    while (OpenNextBackend())
    {
        DecodeOutcome replayOutcome = DecodeOutcome::Ok;
        for (const auto& cached : replay_)
        {
            replayOutcome = Decode(cached.get());
            if (replayOutcome == DecodeOutcome::HardwareFailure)
                break;
        }
        if (replayOutcome != DecodeOutcome::HardwareFailure &&
            (replay_.empty() || packet != replay_.back().get()))
            replayOutcome = Decode(packet);
        if (replayOutcome != DecodeOutcome::HardwareFailure ||
            frames_.GetProducedCount() != producedAtStart_ || nextBackend_ > lastBackend_)
            return replayOutcome;
    }
    return DecodeOutcome::HardwareFailure;
}

StreamDecoder::DecodeOutcome StreamDecoder::Decode(const AVPacket* packet)
{
    hwRuntimeFailed_ = false;
    int result = avcodec_send_packet(codecCtx_, packet);
    if (result == AVERROR(EAGAIN))
    {
        const int drainResult = ReceiveFrames();
        if (ShouldRetryBackend())
            return DecodeOutcome::HardwareFailure;
        if (drainResult != AVERROR(EAGAIN))
            return drainResult == AVERROR_INVALIDDATA ? DecodeOutcome::BitstreamError
                                                      : (openedBackend_ != INSTA360_HW_SOFTWARE && hwFormatSelected_
                                                             ? DecodeOutcome::HardwareFailure
                                                             : DecodeOutcome::BitstreamError);
        result = avcodec_send_packet(codecCtx_, packet);
    }
    if (ShouldRetryBackend())
        return DecodeOutcome::HardwareFailure;
    if (result < 0)
    {
        // Pre-IDR / malformed bitstream packets return AVERROR_INVALIDDATA on all decoders;
        // do NOT treat them as hardware backend failures unless SelectFormat rejected HW.
        if (result == AVERROR_INVALIDDATA)
            return DecodeOutcome::BitstreamError;
        if (openedBackend_ != INSTA360_HW_SOFTWARE && hwFormatSelected_)
        {
            hwRuntimeFailed_ = true;
            return DecodeOutcome::HardwareFailure;
        }
        return DecodeOutcome::BitstreamError;
    }

    result = ReceiveFrames();
    if (ShouldRetryBackend())
        return DecodeOutcome::HardwareFailure;
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
        return DecodeOutcome::Ok;
    if (result == AVERROR_INVALIDDATA)
        return DecodeOutcome::BitstreamError;
    if (openedBackend_ != INSTA360_HW_SOFTWARE && hwFormatSelected_)
    {
        hwRuntimeFailed_ = true;
        return DecodeOutcome::HardwareFailure;
    }
    return DecodeOutcome::BitstreamError;
}

int StreamDecoder::ReceiveFrames()
{
    for (;;)
    {
        const int result = avcodec_receive_frame(codecCtx_, frame_);
        if (result < 0)
            return result;
        bool published = false;
        try
        {
            published = PublishFrame();
        }
        catch (const std::bad_alloc&)
        {
        }
        av_frame_unref(frame_);
        av_frame_unref(swFrame_);
        if (!published)
            return AVERROR_EXTERNAL;
    }
}

bool StreamDecoder::ShouldRetryBackend() const
{
    return (hwFormatRejected_ || hwRuntimeFailed_) && nextBackend_ <= lastBackend_ &&
        frames_.GetProducedCount() == producedAtStart_;
}

bool StreamDecoder::PublishFrame()
{
    // FFmpeg can renegotiate to software after a driver rejects its first hardware surface.
    if (ShouldRetryBackend())
        return false;

    const AVFrame* source = frame_;
    if (hwPixFmt_ != AV_PIX_FMT_NONE && frame_->format == hwPixFmt_)
    {
        if (av_hwframe_transfer_data(swFrame_, frame_, 0) < 0)
        {
            hwRuntimeFailed_ = true;
            return false;
        }
        source = swFrame_;
    }

    auto format = static_cast<AVPixelFormat>(source->format);
    const auto range = source->color_range != AVCOL_RANGE_UNSPECIFIED ? source->color_range : frame_->color_range;
    bool fullRange = range == AVCOL_RANGE_JPEG;
    switch (format)
    {
        case AV_PIX_FMT_YUVJ420P: format = AV_PIX_FMT_YUV420P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ422P: format = AV_PIX_FMT_YUV422P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ444P: format = AV_PIX_FMT_YUV444P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ440P: format = AV_PIX_FMT_YUV440P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ411P: format = AV_PIX_FMT_YUV411P; fullRange = true; break;
        default: break;
    }

    const int width = source->width;
    const int height = source->height;
    const auto colorspace = source->colorspace != AVCOL_SPC_UNSPECIFIED ? source->colorspace : frame_->colorspace;
    const int swsColorspace = SwsColorspace(colorspace);
    const bool nv12 = outputFormat_ == INSTA360_FMT_NV12;
    auto output = frames_.AcquireWriteBuffer(width, height, outputFormat_);
    if (!output)
        return false;

    bool converted = false;
    if (nv12 && (format == AV_PIX_FMT_NV12 || format == AV_PIX_FMT_YUV420P))
    {
        converted = CopyNV12(*source, format == AV_PIX_FMT_YUV420P, *output);
    }
    else
    {
        // FFmpeg's unscaled high-bit-depth semiplanar converter can misread tail samples.
        double identityCoefficients[] = {0.0, 1.0, 0.0};
        SwsVector identity{identityCoefficients, 3};
        SwsFilter identityFilter{&identity, nullptr, nullptr, nullptr};
        const auto* descriptor = nv12 ? av_pix_fmt_desc_get(format) : nullptr;
        const bool shiftedSemiplanar = descriptor && descriptor->nb_components == 3 &&
            descriptor->comp[0].shift > 0 && descriptor->comp[0].plane != descriptor->comp[1].plane &&
            descriptor->comp[1].plane == descriptor->comp[2].plane;
        sws_ = sws_getCachedContext(sws_, width, height, format, width, height,
            nv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_RGBA, SWS_BILINEAR,
            shiftedSemiplanar ? &identityFilter : nullptr, nullptr, nullptr);
        const int* coefficients = sws_getCoefficients(swsColorspace);
        if (sws_ && sws_setColorspaceDetails(sws_, coefficients, fullRange, coefficients,
                !nv12 || fullRange, 0, 1 << 16, 1 << 16) >= 0)
        {
            uint8_t* destination[] = {
                nv12 ? output->yData.data() : output->rgbaData.data() + static_cast<size_t>(height - 1) * output->stride,
                nv12 ? output->uvData.data() : nullptr, nullptr, nullptr
            };
            const int strides[] = {nv12 ? output->yStride : -output->stride, output->uvStride, 0, 0};
            converted = sws_scale(sws_, source->data, source->linesize, 0, height, destination, strides) == height;
        }
    }
    if (!converted)
    {
        frames_.Recycle(std::move(output));
        return false;
    }

    const auto timestamp = frame_->best_effort_timestamp;
    output->colorSpace = StreamColorspace(swsColorspace);
    output->fullRange = fullRange;
    output->timestampMs = timestamp == AV_NOPTS_VALUE ? 0 : timestamp;
    output->frameIndex = frames_.GetProducedCount() - producedAtStart_ + 1;
    frames_.PushReady(std::move(output));
    return true;
}

void StreamDecoder::FreeResources()
{
    avcodec_free_context(&codecCtx_);
    av_frame_free(&frame_);
    av_frame_free(&swFrame_);
    av_buffer_unref(&hwDeviceCtx_);
    sws_freeContext(sws_);
    sws_ = nullptr;
    hwPixFmt_ = AV_PIX_FMT_NONE;
    hwFormatSelected_ = hwFormatRejected_ = hwRuntimeFailed_ = false;
    activeBackend_ = INSTA360_HW_AUTO;
}

void StreamDecoder::Stop()
{
    std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
    StopLocked();
}

void StreamDecoder::StopLocked()
{
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        running_ = false;
        work_.clear();
        flushCompleted_ = flushRequested_;
    }
    workChanged_.notify_all();
    if (worker_.joinable())
        worker_.join();
    if (codecCtx_)
        avcodec_flush_buffers(codecCtx_);
    FreeResources();
    replay_.clear();
    frames_.Clear();
}

void StreamDecoder::GetStats(Insta360StreamStats& stats) const
{
    std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
    stats.packetsReceived = packetsReceived_;
    stats.packetsDropped = packetsDropped_;
    stats.framesDecoded = frames_.GetProducedCount() - producedAtStart_;
    stats.framesRendered = framesRendered_;
    stats.framesDropped = frames_.GetDroppedCount() - droppedAtStart_;
    frames_.GetLatestResolution(stats.width, stats.height);
    stats.activeBackend = GetActiveBackend();
    stats.queuedFrames = static_cast<int32_t>(frames_.GetQueuedCount());
}

Insta360StreamStats StreamDecoder::GetStats() const
{
    Insta360StreamStats stats{};
    GetStats(stats);
    return stats;
}
