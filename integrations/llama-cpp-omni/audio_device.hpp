#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace omni::staged {

// The control thread is the only caller. Device callbacks only move PCM
// through preallocated SPSC storage and cannot access the inference runtime.
class AudioDevice {
public:
    AudioDevice(bool capture, bool playback);
    ~AudioDevice();
    bool read_unit(std::span<std::int16_t> unit);
    void stop_capture();
    bool can_play(std::size_t frames) const;
    void play(std::span<const float> pcm);
    void invalidate_playback();
    bool playback_pending() const;
    void finish_playback();
    void check() const;
    std::size_t device_frames() const;
    std::size_t captured_frames() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace omni::staged
