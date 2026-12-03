#include "audio_device.hpp"

#include <stdexcept>

#if defined(__APPLE__)
#include "engine.hpp"
#include "pcm_ring.hpp"

#include <AudioToolbox/AudioQueue.h>
#include <chrono>
#include <string>
#include <thread>

namespace omni::staged {
namespace {

using namespace std::chrono_literals;

void require_audio(OSStatus status, const char* operation) {
    if (status) throw std::runtime_error(std::string(operation) + " (CoreAudio OSStatus " + std::to_string(status) + ')');
}

template<class Sample> AudioStreamBasicDescription format(unsigned rate, bool floating) {
    AudioStreamBasicDescription result{};
    result.mSampleRate = rate;
    result.mFormatID = kAudioFormatLinearPCM;
    result.mFormatFlags = kAudioFormatFlagIsPacked | (floating ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger);
    result.mBytesPerPacket = result.mBytesPerFrame = sizeof(Sample);
    result.mFramesPerPacket = result.mChannelsPerFrame = 1;
    result.mBitsPerChannel = sizeof(Sample) * 8;
    return result;
}

struct Queue {
    AudioQueueRef handle = nullptr;
    ~Queue() { if (handle) AudioQueueDispose(handle, true); }
};

} // namespace

struct AudioDevice::Impl {
    PcmRing<std::int16_t> input{capture_rate * 8};
    PcmRing<float> output{sample_rate * 8};
    std::atomic<OSStatus> error{};
    std::atomic<bool> overflow{};
    std::atomic<bool> draining{};
    std::atomic<bool> capture_stopping{};
    std::atomic<bool> output_busy{};
    std::atomic<std::size_t> mic_frames{};
    std::atomic<std::size_t> played{};
    // Destroy the queues before releasing callback state.
    Queue capture;
    Queue playback;

    static void on_input(void* context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                         const AudioTimeStamp*, UInt32, const AudioStreamPacketDescription*) noexcept {
        auto& self = *static_cast<Impl*>(context);
        if (self.capture_stopping.load(std::memory_order_acquire)) return;
        const auto frames = buffer->mAudioDataByteSize / sizeof(std::int16_t);
        if (frames && !self.input.push({static_cast<const std::int16_t*>(buffer->mAudioData), frames})) {
            self.overflow.store(true, std::memory_order_relaxed);
        }
        self.mic_frames.fetch_add(frames, std::memory_order_relaxed);
        if (const auto result = AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr)) {
            if (!self.capture_stopping.load(std::memory_order_acquire)) self.error.store(result, std::memory_order_relaxed);
        }
    }

    static void on_output(void* context, AudioQueueRef queue, AudioQueueBufferRef buffer) noexcept {
        auto& self = *static_cast<Impl*>(context);
        self.output_busy.store(true, std::memory_order_relaxed);
        if (!self.draining.load(std::memory_order_acquire)) {
            std::span pcm(static_cast<float*>(buffer->mAudioData), buffer->mAudioDataBytesCapacity / sizeof(float));
            std::fill(pcm.begin(), pcm.end(), 0.0f);
            buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
            const auto frames = self.output.pop(pcm);
            if (const auto result = AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr)) {
                self.error.store(result, std::memory_order_relaxed);
            } else {
                self.played.fetch_add(frames, std::memory_order_relaxed);
            }
        }
        self.output_busy.store(false, std::memory_order_release);
    }
};

AudioDevice::AudioDevice(bool capture, bool playback) : impl_(std::make_unique<Impl>()) {
    if (playback) {
        auto spec = format<float>(sample_rate, true);
        auto& queue = impl_->playback.handle;
        require_audio(AudioQueueNewOutput(&spec, Impl::on_output, impl_.get(), nullptr, nullptr, 0, &queue),
                      "open default playback device");
        for (int i = 0; i < 3; ++i) {
            AudioQueueBufferRef buffer = nullptr;
            require_audio(AudioQueueAllocateBuffer(queue, sample_rate / 50 * sizeof(float), &buffer), "allocate playback buffer");
            Impl::on_output(impl_.get(), queue, buffer);
            check();
        }
        require_audio(AudioQueueStart(queue, nullptr), "start playback");
    }
    if (capture) {
        auto spec = format<std::int16_t>(capture_rate, false);
        auto& queue = impl_->capture.handle;
        require_audio(AudioQueueNewInput(&spec, Impl::on_input, impl_.get(), nullptr, nullptr, 0, &queue),
                      "open default microphone; check macOS microphone permission");
        for (int i = 0; i < 3; ++i) {
            AudioQueueBufferRef buffer = nullptr;
            require_audio(AudioQueueAllocateBuffer(queue, capture_rate / 50 * sizeof(std::int16_t), &buffer),
                          "allocate capture buffer");
            require_audio(AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr), "enqueue capture buffer");
        }
        require_audio(AudioQueueStart(queue, nullptr), "start microphone; check macOS microphone permission");
    }
}

AudioDevice::~AudioDevice() = default;

bool AudioDevice::read_unit(std::span<std::int16_t> unit) {
    check();
    return impl_->input.available() >= unit.size() && impl_->input.pop(unit) == unit.size();
}

void AudioDevice::stop_capture() {
    if (auto queue = impl_->capture.handle) {
        impl_->capture_stopping.store(true, std::memory_order_release);
        require_audio(AudioQueueDispose(queue, true), "stop microphone");
        impl_->capture.handle = nullptr;
    }
}

bool AudioDevice::can_play(std::size_t frames) const {
    check();
    return impl_->output.free() >= frames;
}

void AudioDevice::play(std::span<const float> pcm) {
    if (!impl_->output.push(pcm)) throw std::logic_error("playback capacity was not reserved before commit");
}

void AudioDevice::invalidate_playback() { impl_->output.discard(); }

bool AudioDevice::playback_pending() const { return impl_->output.available() != 0; }

void AudioDevice::finish_playback() {
    if (!impl_->playback.handle) return;
    const auto queue = impl_->playback.handle;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    impl_->draining.store(true, std::memory_order_release);
    while (impl_->output_busy.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("playback callback did not return");
        std::this_thread::sleep_for(5ms);
    }
    require_audio(AudioQueueStop(queue, false), "drain playback device buffers");
    for (;;) {
        UInt32 running = 0;
        UInt32 size = sizeof(running);
        require_audio(AudioQueueGetProperty(queue, kAudioQueueProperty_IsRunning, &running, &size), "read playback state");
        if (!running) break;
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("playback device did not stop after drain");
        std::this_thread::sleep_for(5ms);
    }
    check();
}

void AudioDevice::check() const {
    require_audio(impl_->error.load(std::memory_order_relaxed), "device callback failed");
    if (impl_->overflow.load(std::memory_order_relaxed)) {
        throw std::runtime_error("microphone overrun: inference fell behind the bounded capture queue");
    }
}

std::size_t AudioDevice::device_frames() const { return impl_->played.load(std::memory_order_relaxed); }
std::size_t AudioDevice::captured_frames() const { return impl_->mic_frames.load(std::memory_order_relaxed); }

} // namespace omni::staged

#else

namespace omni::staged {
struct AudioDevice::Impl {};
AudioDevice::AudioDevice(bool, bool) { throw std::runtime_error("--mic and --play require a macOS CoreAudio build"); }
AudioDevice::~AudioDevice() = default;
bool AudioDevice::read_unit(std::span<std::int16_t>) { return false; }
void AudioDevice::stop_capture() {}
bool AudioDevice::can_play(std::size_t) const { return false; }
void AudioDevice::play(std::span<const float>) {}
void AudioDevice::invalidate_playback() {}
bool AudioDevice::playback_pending() const { return false; }
void AudioDevice::finish_playback() {}
void AudioDevice::check() const {}
std::size_t AudioDevice::device_frames() const { return 0; }
std::size_t AudioDevice::captured_frames() const { return 0; }
} // namespace omni::staged

#endif
