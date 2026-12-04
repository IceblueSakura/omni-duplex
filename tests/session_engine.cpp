// Link-time substitute for device work, not a second implementation of the
// control loop. Test-owned gate files keep work outstanding until the host
// receives the actual interrupt/finish acknowledgement (not a timed sleep).
#include "audio_device.hpp"
#include "engine.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

namespace omni::staged {
namespace {
std::filesystem::path root;
bool held(const char* stage) { return std::filesystem::exists(root / (std::string("hold.") + stage)); }
void gate(const char* stage) {
    while (held(stage)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
} // namespace

struct Engine::Impl { std::uint64_t epoch = 1; bool open = false; };
Engine::Engine(const EngineConfig& config) : impl_(std::make_unique<Impl>()) {
    root = std::filesystem::path(config.scratch).parent_path();
    while (std::filesystem::exists(root.parent_path() / "hold.Load")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
Engine::~Engine() = default;
void Engine::enter_epoch(std::uint64_t epoch) {
    if (impl_->epoch != epoch) { impl_->open = false; impl_->epoch = epoch; }
}
bool Engine::open_turn(std::uint64_t epoch) const { return impl_->open && impl_->epoch == epoch; }
Encoded Engine::encode(const std::string&) { gate("Encode"); return {{1}, 1}; }
Encoded Engine::encode(const std::vector<std::int16_t>&) { throw std::logic_error("unexpected capture"); }
Decoded Engine::decode(Encoded&, bool last) {
    gate("LLM"); return {.text = "分段\n\"test\"", .speaks = true, .finish_turn = last};
}
Tokens Engine::synthesize(Decoded& input) {
    gate("TTS"); impl_->open = !input.finish_turn; return {{1}, input.finish_turn};
}
Pcm Engine::waveform(const Tokens& input, std::atomic_bool* vocoder_started) {
    if (vocoder_started) vocoder_started->store(true, std::memory_order_relaxed);
    gate("T2W");
    if (vocoder_started) vocoder_started->store(false, std::memory_order_relaxed);
    return {{0.25f, -0.25f}, 1, input.final};
}

struct AudioDevice::Impl { std::size_t frames = 0; };
AudioDevice::AudioDevice(bool, bool) : impl_(std::make_unique<Impl>()) {}
AudioDevice::~AudioDevice() = default;
bool AudioDevice::read_unit(std::span<std::int16_t>) { throw std::logic_error("unexpected capture"); }
void AudioDevice::stop_capture() {}
bool AudioDevice::can_play(std::size_t) const { return !held("render"); }
void AudioDevice::play(std::span<const float> pcm) { impl_->frames += pcm.size(); }
void AudioDevice::invalidate_playback() {
    // Observe the durable trace prefix at the device boundary, not at the
    // later command acknowledgement. The fixture never opens a real device.
    std::ofstream(root / "cut-offsets", std::ios::app) << std::filesystem::file_size(root / "runtime.ndjson") << '\n';
}
bool AudioDevice::playback_pending() const { return false; }
void AudioDevice::finish_playback() {}
void AudioDevice::check() const {}
std::size_t AudioDevice::device_frames() const { return impl_->frames; }
std::size_t AudioDevice::captured_frames() const { return 0; }
} // namespace omni::staged
