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

void configure_fixture(const std::filesystem::path& path) { root = path; }
ModelBundle::ModelBundle(const BundleConfig&) {
    while (std::filesystem::exists(root.parent_path() / "hold.Load")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
ModelBundle::~ModelBundle() = default;

struct DuplexSession::Impl { std::uint64_t epoch = 1; bool open = false; };
DuplexSession::DuplexSession(ModelBundle&, const SessionConfig&) : impl_(std::make_unique<Impl>()) {}
DuplexSession::~DuplexSession() = default;
bool DuplexSession::vision_loaded() const { return false; }
void DuplexSession::enter_epoch(std::uint64_t epoch) {
    if (impl_->epoch != epoch) { impl_->open = false; impl_->epoch = epoch; }
}
bool DuplexSession::open_turn(std::uint64_t epoch) const { return impl_->open && impl_->epoch == epoch; }
Encoded DuplexSession::encode(const FileUnit&) { gate("Encode"); return {{1}, 1, {}}; }
Encoded DuplexSession::encode(const std::vector<std::int16_t>&, const std::vector<std::uint8_t>&) {
    throw std::logic_error("unexpected capture");
}
void DuplexSession::set_listen_prob_scale(float) {}
Decoded DuplexSession::decode(Encoded&, bool last, UnitFlags flags) {
    gate("LLM");
    if (flags.force_listen) return {.listen = true};
    return {.text = "分段\n\"test\"", .speaks = true, .finish_turn = last};
}
std::optional<KvTelemetry> DuplexSession::maintain_kv() { return std::nullopt; }
void DuplexSession::begin_llm() {}
void DuplexSession::invalidate_llm() noexcept {}
bool DuplexSession::retire_llm(std::uint64_t, std::uint64_t, Encoded&&, Decoded&) { return true; }
void DuplexSession::recover_kv() {}
Tokens DuplexSession::synthesize(Decoded& input) {
    gate("TTS"); impl_->open = !input.finish_turn; return {{1}, input.finish_turn};
}
Pcm DuplexSession::waveform(const Tokens& input, std::atomic_bool* vocoder_started) {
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
