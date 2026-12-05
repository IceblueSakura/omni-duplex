#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <span>
#include <vector>

namespace omni::staged {

// Exactly one producer and one consumer. Discard moves an epoch cut on the
// producer side; only the consumer advances the read cursor or touches a
// read region, so the producer cannot overwrite a callback's in-use buffer.
template<class Sample> class PcmRing {
public:
    explicit PcmRing(std::size_t capacity) : data_(capacity) {}

    [[nodiscard]] std::size_t available() const noexcept {
        const auto read = read_.load(std::memory_order_acquire);
        return write_.load(std::memory_order_acquire) - read;
    }

    [[nodiscard]] std::size_t free() const noexcept { return data_.size() - available(); }

    bool push(std::span<const Sample> pcm) noexcept {
        const auto write = write_.load(std::memory_order_relaxed);
        const auto free_space = data_.size() - (write - read_.load(std::memory_order_acquire));
        if (pcm.size() > free_space) return false;
        const auto index = write % data_.size();
        const auto head = std::min(pcm.size(), data_.size() - index);
        std::copy_n(pcm.data(), head, data_.data() + index);
        std::copy(pcm.begin() + head, pcm.end(), data_.begin());
        write_.store(write + pcm.size(), std::memory_order_release);
        return true;
    }

    // On playback the destination is already zero-filled. Recheck the epoch
    // cut after the copy, immediately before handing this buffer to the OS.
    std::size_t pop(std::span<Sample> pcm) noexcept {
        const auto start = std::max(read_.load(std::memory_order_relaxed), cut_.load(std::memory_order_acquire));
        const auto count = std::min(pcm.size(), write_.load(std::memory_order_acquire) - start);
        const auto index = start % data_.size();
        const auto head = std::min(count, data_.size() - index);
        std::copy_n(data_.data() + index, head, pcm.data());
        std::copy_n(data_.data(), count - head, pcm.data() + head);
        const auto cut = cut_.load(std::memory_order_acquire);
        const auto stale = cut > start ? std::min(count, cut - start) : 0;
        std::fill_n(pcm.data(), stale, Sample{});
        read_.store(start + count, std::memory_order_release);
        return count - stale;
    }

    void discard() noexcept {
        cut_.store(write_.load(std::memory_order_relaxed), std::memory_order_release);
    }

private:
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    std::vector<Sample> data_;
    alignas(128) std::atomic<std::size_t> read_{};
    alignas(128) std::atomic<std::size_t> write_{};
    alignas(128) std::atomic<std::size_t> cut_{};
};

} // namespace omni::staged
