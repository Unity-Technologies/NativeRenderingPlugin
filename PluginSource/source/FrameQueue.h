#pragma once

#include "RenderingPluginInterface.h"

#include <atomic>
#include <cassert>
#include <deque>
#include <limits>
#include <mutex>
#include <utility>

class BoundedFrameQueue
{
public:
    explicit BoundedFrameQueue(size_t maxQueued = 2, size_t maxPoolSize = 4)
        : maxQueued_(maxQueued), maxPoolSize_(maxPoolSize)
    {
        pool_.reserve(maxPoolSize_);
    }

    std::shared_ptr<DecodedFrameBuffer> AcquireWriteBuffer(int width, int height,
        Insta360PixelFormat format = INSTA360_FMT_RGBA)
    {
        if (width <= 0 || height <= 0 || (format != INSTA360_FMT_RGBA && format != INSTA360_FMT_NV12))
            return nullptr;

        const bool nv12 = format == INSTA360_FMT_NV12;
        const int uvWidth = nv12 ? width / 2 + width % 2 : 0;
        const int uvHeight = nv12 ? height / 2 + height % 2 : 0;
        const int maxStride = (std::numeric_limits<int>::max)();
        if (nv12 ? uvWidth > maxStride / 2 : width > maxStride / 4)
            return nullptr;

        const int rowBytes = nv12 ? width : width * 4;
        const int uvStride = uvWidth * 2;
        const size_t maxSize = (std::numeric_limits<size_t>::max)();
        if (static_cast<size_t>(height) > maxSize / rowBytes ||
            (nv12 && static_cast<size_t>(uvHeight) > maxSize / uvStride))
            return nullptr;

        auto frame = AcquireBuffer();
        ResetGpuFields(*frame);
        const auto size = static_cast<size_t>(rowBytes) * height;
        if (nv12)
        {
            frame->yData.resize(size);
            frame->uvData.resize(static_cast<size_t>(uvStride) * uvHeight);
        }
        else
        {
            frame->rgbaData.resize(size);
        }
        frame->width = width;
        frame->height = height;
        frame->stride = nv12 ? 0 : rowBytes;
        frame->yStride = nv12 ? rowBytes : 0;
        frame->uvStride = uvStride;
        frame->uvWidth = uvWidth;
        frame->uvHeight = uvHeight;
        frame->format = format;
        frame->colorSpace = INSTA360_CS_BT709;
        frame->fullRange = 0;
        frame->timestampMs = 0;
        frame->frameIndex = 0;
        return frame;
    }

    std::shared_ptr<DecodedFrameBuffer> AcquireGpuFrameBuffer(int width, int height)
    {
        if (width <= 0 || height <= 0)
            return nullptr;

        auto frame = AcquireBuffer();
        ResetGpuFields(*frame);
        frame->width = width;
        frame->height = height;
        frame->uvWidth = width / 2 + width % 2;
        frame->uvHeight = height / 2 + height % 2;
        frame->stride = frame->yStride = frame->uvStride = 0;
        frame->format = INSTA360_FMT_NV12;
        frame->isGpuFrame = true;
        frame->colorSpace = INSTA360_CS_BT709;
        frame->fullRange = 0;
        frame->timestampMs = 0;
        frame->frameIndex = 0;
        return frame;
    }

    void PushReady(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        if (!frame)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        const int width = frame->width;
        const int height = frame->height;
        const uint32_t colorInfo = (static_cast<uint32_t>(frame->colorSpace) << 2) |
            (frame->fullRange ? 2u : 0u) | 1u;
        ready_.push_back(std::move(frame));
        latestColorInfo_ = colorInfo;
        latestResolution_ = (static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height);
        ++framesProduced_;
        if (ready_.size() > maxQueued_)
            DropOldest();
        assert(ready_.size() <= maxQueued_);
    }

    std::shared_ptr<DecodedFrameBuffer> TryPopLatest(uint64_t* generation = nullptr)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (ready_.size() > 1)
            DropOldest();
        if (ready_.empty())
            return nullptr;
        if (generation)
            *generation = generation_;
        auto frame = std::move(ready_.front());
        ready_.pop_front();
        return frame;
    }

    void RetryLatest(std::shared_ptr<DecodedFrameBuffer> frame, uint64_t generation)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation == generation_ && ready_.empty())
        {
            ready_.push_back(std::move(frame));
            return;
        }
        if (generation == generation_)
            ++framesDropped_;
        RecycleLocked(std::move(frame));
    }

    void Recycle(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        RecycleLocked(std::move(frame));
    }

    void Drop(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        Recycle(std::move(frame));
        ++framesDropped_;
    }

    void Clear(bool resetResolution = true)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++generation_;
        while (!ready_.empty())
        {
            RecycleLocked(std::move(ready_.front()));
            ready_.pop_front();
        }
        if (resetResolution)
        {
            latestResolution_ = 0;
            latestColorInfo_ = 0;
        }
    }

    bool GetLatestResolution(int& width, int& height) const
    {
        const uint64_t resolution = latestResolution_;
        width = static_cast<int>(resolution >> 32);
        height = static_cast<int>(static_cast<uint32_t>(resolution));
        return width > 0 && height > 0;
    }

    bool GetLatestColorInfo(int& outColorSpace, int& outFullRange) const
    {
        const uint32_t colorInfo = latestColorInfo_;
        if ((colorInfo & 1u) == 0)
            return false;
        outColorSpace = static_cast<int>(colorInfo >> 2);
        outFullRange = (colorInfo & 2u) != 0;
        return true;
    }

    uint64_t GetProducedCount() const { return framesProduced_; }
    uint64_t GetDroppedCount() const { return framesDropped_; }
    uint64_t GetPoolAllocCount() const { return poolAllocCount_; }

    size_t GetQueuedCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return ready_.size();
    }

private:
    std::shared_ptr<DecodedFrameBuffer> AcquireBuffer()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pool_.empty())
            {
                auto frame = std::move(pool_.back());
                pool_.pop_back();
                return frame;
            }
        }
        auto frame = std::make_shared<DecodedFrameBuffer>();
        ++poolAllocCount_;
        return frame;
    }

    static void ResetGpuFields(DecodedFrameBuffer& frame)
    {
        frame.gpuFrameOwner.reset();
        frame.isGpuFrame = false;
        frame.gpuTexture = nullptr;
        frame.gpuUvTexture = nullptr;
        frame.gpuSubresourceIndex = 0;
        frame.gpuSyncFence = nullptr;
        frame.gpuSyncFenceValue = 0;
    }

    void RecycleLocked(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        if (!frame)
            return;
        ResetGpuFields(*frame);
        if (frame.use_count() == 1 && pool_.size() < maxPoolSize_)
            pool_.push_back(std::move(frame));
    }

    void DropOldest()
    {
        RecycleLocked(std::move(ready_.front()));
        ready_.pop_front();
        ++framesDropped_;
    }

    const size_t maxQueued_;
    const size_t maxPoolSize_;
    mutable std::mutex mutex_;
    std::deque<std::shared_ptr<DecodedFrameBuffer>> ready_;
    uint64_t generation_ = 0;
    std::vector<std::shared_ptr<DecodedFrameBuffer>> pool_;
    std::atomic<uint64_t> latestResolution_{0};
    std::atomic<uint32_t> latestColorInfo_{0};
    std::atomic<uint64_t> framesProduced_{0};
    std::atomic<uint64_t> framesDropped_{0};
    std::atomic<uint64_t> poolAllocCount_{0};
};
