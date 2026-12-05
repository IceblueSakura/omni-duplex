#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace omni::staged {

struct BundleProgress {
    enum class Stage { Validating, Llm, Tts, Apm, Vpm, Token2Wav, WarmingUp };
    void (*callback)(const char*, float, void*) = nullptr;
    void* user_data = nullptr;

    void report(Stage stage, bool vision = false) const noexcept;
};

struct BundleConfig {
    std::string model;
    std::string audio_model;
    std::string tts_model;
    std::string voice;
    int gpu_layers = 99;
    std::string vocoder_device = "gpu:0";
    std::string vision_model; // optional path; may be absent on disk until requested
    bool enable_vision = false;
    int n_ctx = 4096;
    int n_threads = 4;
};

struct VoiceProfile {
    std::string reference_audio;
    std::string prompt_cache_path; // empty selects the bundle's default unless prompt_bundle_dir is set
    std::string prompt_bundle_dir;
};

struct SlidingWindow {
    int high_water_tokens = 0; // both zero selects defaults from the actual context size
    int low_water_tokens = 0;
};

struct SessionConfig {
    std::string system_prompt = "Streaming Duplex Conversation! You are a helpful assistant.";
    int startup_listen = 3;
    bool streaming = true;
    std::optional<SlidingWindow> sliding_window;
    float listen_prob_scale = 1.0f;
    int max_new_speak_tokens_per_chunk = 26;
    float llm_temperature = 0.8f;
    float tts_temperature = 0.8f;
};

struct UnitFlags {
    bool force_listen = false;
};

struct FileUnit {
    std::string wav;
    std::string image; // optional image for this input only
    UnitFlags flags;
    int max_slice_nums = 1;
    std::string user_text;
};

struct Encoded {
    std::vector<float> embedding;
    int positions = 0;
    std::vector<std::vector<float>> vision_chunks; // overview, then tiles
    std::optional<double> ms_apm;
    std::optional<double> ms_vpm;
    std::string user_text;
    std::vector<std::int32_t> user_text_tokens;
};

struct ConditionChunk {
    std::vector<std::int32_t> ids;
    std::vector<float> hidden;
    int width;
};

struct KvTelemetry {
    int used;
    int capacity;
    int system_preserved;
    int dropped_turns;
    int dropped_units;
    std::uint64_t revision;
    std::uint64_t rolled_back_units;
    std::uint64_t rolled_back_tokens;
};

struct ReplayToken {
    std::int32_t id;
    bool sampled;
    bool text;
};

struct Decoded {
    std::string text;
    std::vector<ConditionChunk> conditions;
    bool speaks = false;
    bool listen = false;
    bool finish_turn = false;
    double ms_llm_prefill = 0.0;
    double ms_llm_decode = 0.0;
    std::vector<ReplayToken> kv_body;
    std::optional<std::int32_t> sampled_tail;
};

struct Tokens { std::vector<std::int32_t> values; bool final = false; double ms_tts = 0.0; };
struct Pcm {
    std::vector<float> samples;
    std::size_t windows = 0;
    bool final = false;
    std::optional<double> ms_t2w_mel;
    std::optional<double> ms_t2w_vocoder;
};
inline constexpr int sample_rate = 24000;
inline constexpr int capture_rate = 16000;
inline constexpr double max_listen_prob_scale = 8.0;
inline constexpr int max_speak_tokens_per_chunk = 32;
inline constexpr float max_sampling_temperature = 2.0f;

// One loaded bundle can serve consecutive sessions without remapping weights.
// The mutable inference contexts can be leased by at most one session.
class ModelBundle {
public:
    explicit ModelBundle(const BundleConfig& config);
    ModelBundle(const BundleConfig& config, const BundleProgress& progress);
    ~ModelBundle();
    ModelBundle(const ModelBundle&) = delete;
    ModelBundle& operator=(const ModelBundle&) = delete;
    bool set_voice(const VoiceProfile& profile); // idle only; returns whether the voice changed
    bool set_vision_loaded(bool enabled); // idle only; returns whether state changed
    bool vision_loaded() const;

private:
    friend class DuplexSession;
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

// Encode exclusively uses APM (and optionally VPM) and may overlap CPU
// vocoder work. Change VPM residency only without an Encode job. Retire all
// jobs before destruction; a quarantined device must not be reset or reused.
class DuplexSession {
public:
    DuplexSession(ModelBundle& bundle, const SessionConfig& config);
    ~DuplexSession();
    int kv_system_tokens() const;
    void enter_epoch(std::uint64_t epoch);
    bool open_turn(std::uint64_t epoch) const; // only query after worker retirement
    Encoded encode(const FileUnit& input);
#ifdef OMNI_SESSION_FIXTURE
    // The model-free CLI fixture still supplies the legacy PCM-only seam.
    Encoded encode(const std::vector<std::int16_t>& input, const std::vector<std::uint8_t>& image_bytes = {});
#else
    Encoded encode(const std::vector<std::int16_t>& input, const std::vector<std::uint8_t>& image_bytes = {},
                   int max_slice_nums = 1, std::string user_text = {});
#endif
    // Owner only, before dispatch and without an LLM writer. Returns KV after a capacity-driven slide.
    std::optional<KvTelemetry> prepare_input_kv(Encoded& input, std::optional<KvTelemetry>* before_slide = nullptr);
    bool set_vision_loaded(bool enabled);
    bool vision_loaded() const;
    void set_listen_prob_scale(float scale); // serialize with decode
    Decoded decode(Encoded& input, bool last_input, UnitFlags flags = {});
    void begin_llm(); // owner, before dispatch
    void invalidate_llm() noexcept; // owner, logical only, even with an active writer
    bool retire_llm(std::uint64_t unit, std::uint64_t epoch, Encoded&& input, Decoded& result);
    void rollback_unheard(std::uint64_t new_epoch) noexcept; // request, not a physical KV write
    void recover_kv(); // serialized after worker retirement, before any new LLM job
    void pcm_delivered(std::uint64_t unit, std::uint64_t epoch, std::size_t frames, bool output_only);
    bool ack_playback(std::uint64_t unit, std::uint64_t epoch, std::uint64_t frames);
    // Owner-thread checkpoint: call after LLM retires, while Active and before
    // dispatching another LLM write. On resume, service it before new LLM work.
    std::optional<KvTelemetry> maintain_kv();
    std::optional<KvTelemetry> maintain_kv(std::optional<KvTelemetry>* before_slide);
    std::optional<KvTelemetry> kv_status() const; // only without an LLM writer
    Tokens synthesize(Decoded& input);
    Pcm waveform(const Tokens& input, std::atomic_bool* vocoder_started);

private:
    std::optional<KvTelemetry> slide_kv(int target, std::optional<KvTelemetry>* before_slide);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#ifndef OMNI_SESSION_FIXTURE
void install_vocoder_wake(void (*fn)(void*), void* ctx) noexcept;
#endif

} // namespace omni::staged
