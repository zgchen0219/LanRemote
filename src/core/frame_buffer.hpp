#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace lanremote {

class FrameBufferPool;

class FrameBytes : public std::vector<std::uint8_t> {
    using Bytes = std::vector<std::uint8_t>;
    struct Slots {
        std::mutex mutex;
        std::array<Bytes, 4> buffers;
    };
public:
    using Bytes::Bytes;
    using Bytes::operator=;
    FrameBytes() = default;
    FrameBytes(Bytes bytes) : Bytes(std::move(bytes)) {}
    FrameBytes(const FrameBytes& other) : Bytes(other) {}
    FrameBytes& operator=(const FrameBytes& other) {
        Bytes::operator=(other);
        return *this;
    }
    FrameBytes(FrameBytes&&) noexcept = default;
    FrameBytes& operator=(FrameBytes&& other) noexcept {
        if (this != &other) {
            recycle();
            Bytes::operator=(std::move(other));
            pool_ = std::move(other.pool_);
        }
        return *this;
    }
    ~FrameBytes() { recycle(); }

private:
    friend class FrameBufferPool;

    void recycle() noexcept {
        const auto pool = pool_.lock();
        if (!pool || empty()) {
            return;
        }
        const std::lock_guard lock(pool->mutex);
        for (auto& slot : pool->buffers) {
            if (slot.empty()) {
                slot = std::move(static_cast<Bytes&>(*this));
                return;
            }
        }
    }

    std::weak_ptr<Slots> pool_;
};

class FrameBufferPool {
public:
    FrameBytes acquire(std::size_t size) {
        FrameBytes result;
        {
            const std::lock_guard lock(pool_->mutex);
            for (auto& bytes : pool_->buffers) {
                if (bytes.size() == size) {
                    static_cast<std::vector<std::uint8_t>&>(result).swap(bytes);
                    break;
                }
            }
            if (result.empty()) {
                for (auto& bytes : pool_->buffers) {
                    if (!bytes.empty()) {
                        static_cast<std::vector<std::uint8_t>&>(result).swap(bytes);
                        break;
                    }
                }
            }
        }
        if (result.size() != size) {
            // FFmpeg pixel readers may use vector loads past the last visible pixel.
            result.resize(size + 64);
            result.resize(size);
        }
        result.pool_ = pool_;
        return result;
    }

private:
    std::shared_ptr<FrameBytes::Slots> pool_ = std::make_shared<FrameBytes::Slots>();
};

} // namespace lanremote
