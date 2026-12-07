#pragma once

#include "core/types.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace lanremote {

class FrameQueue {
public:
    struct Stats {
        std::size_t size{};
        std::size_t dropped_frames{};
        bool idr_needed{};
        bool closed{};
    };

    explicit FrameQueue(std::size_t capacity = 2) : capacity_(capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("Frame queue capacity must be positive");
        }
    }

    bool push(EncodedVideoPacket frame) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                return false;
            }
            if (frames_.size() == capacity_) {
                idr_needed_ = true;
                if (frame.is_keyframe) {
                    dropped_ += frames_.size();
                    frames_.clear();
                } else {
                    ++dropped_;
                    const auto oldestP = std::ranges::find(frames_, false, &EncodedVideoPacket::is_keyframe);
                    if (oldestP == frames_.end()) {
                        return false;
                    }
                    frames_.erase(oldestP);
                }
            }
            frames_.push_back(std::move(frame));
        }
        ready_.notify_one();
        return true;
    }

    std::optional<EncodedVideoPacket> pop(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        ready_.wait_for(lock, timeout, [this] { return closed_ || !frames_.empty(); });
        if (frames_.empty()) {
            return std::nullopt;
        }
        auto frame = std::move(frames_.front());
        frames_.pop_front();
        return frame;
    }

    bool consumeIdrNeeded() {
        std::lock_guard lock(mutex_);
        return std::exchange(idr_needed_, false);
    }

    Stats stats() const {
        std::lock_guard lock(mutex_);
        return {frames_.size(), dropped_, idr_needed_, closed_};
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<EncodedVideoPacket> frames_;
    std::size_t dropped_{};
    bool idr_needed_{};
    bool closed_{};
};

} // namespace lanremote
