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

    std::shared_ptr<DecodedFrameBuffer> AcquireWriteBuffer(int width, int height)
    {
        if (width <= 0 || height <= 0 || width > (std::numeric_limits<int>::max)() / 4)
            return nullptr;

        const int stride = width * 4;
        if (static_cast<size_t>(height) > (std::numeric_limits<size_t>::max)() / stride)
            return nullptr;

        std::shared_ptr<DecodedFrameBuffer> frame;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pool_.empty())
            {
                frame = std::move(pool_.back());
                pool_.pop_back();
            }
        }
        if (!frame)
        {
            frame = std::make_shared<DecodedFrameBuffer>();
            ++poolAllocCount_;
        }
        const auto size = static_cast<size_t>(stride) * height;
        if (frame->rgbaData.size() != size)
            frame->rgbaData.resize(size);
        frame->width = width;
        frame->height = height;
        frame->stride = stride;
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
        ready_.push_back(std::move(frame));
        latestResolution_ = (static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height);
        ++framesProduced_;
        if (ready_.size() > maxQueued_)
            DropOldest();
        assert(ready_.size() <= maxQueued_);
    }

    std::shared_ptr<DecodedFrameBuffer> TryPopLatest()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (ready_.size() > 1)
            DropOldest();
        if (ready_.empty())
            return nullptr;
        auto frame = std::move(ready_.front());
        ready_.pop_front();
        return frame;
    }

    void Recycle(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        RecycleLocked(std::move(frame));
    }

    void Clear(bool resetResolution = true)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!ready_.empty())
        {
            RecycleLocked(std::move(ready_.front()));
            ready_.pop_front();
        }
        if (resetResolution)
            latestResolution_ = 0;
    }

    bool GetLatestResolution(int& width, int& height) const
    {
        const uint64_t resolution = latestResolution_;
        width = static_cast<int>(resolution >> 32);
        height = static_cast<int>(static_cast<uint32_t>(resolution));
        return width > 0 && height > 0;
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
    void RecycleLocked(std::shared_ptr<DecodedFrameBuffer> frame)
    {
        if (frame && frame.use_count() == 1 && pool_.size() < maxPoolSize_)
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
    std::vector<std::shared_ptr<DecodedFrameBuffer>> pool_;
    std::atomic<uint64_t> latestResolution_{0};
    std::atomic<uint64_t> framesProduced_{0};
    std::atomic<uint64_t> framesDropped_{0};
    std::atomic<uint64_t> poolAllocCount_{0};
};
