#include "engine.hpp"
#include "omni/duplex.h"
#include "omni/kv_interleave.hpp"
#include "staged-kernels.hpp"
#include "vocoder_start.hpp"

#include "omni.h"
#include "sampling.h"
#include "audition.h"
#include "vision.h"
#include "gguf.h"
#include "token2wav/token2wav.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <list>
#include <limits>
#include <stdexcept>
#include <utility>

namespace omni::staged {
namespace {

using Clock = std::chrono::steady_clock;
double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

constexpr std::size_t chunk = 25, lookahead = 3, window_size = chunk + lookahead;
constexpr std::int32_t silence_token = 4218;
// Generation and closing/replay headroom; input tags and pending tail are counted separately.
constexpr int unit_control_reserve = 2 * max_decode_steps + 12;

struct FreeContext {
    void operator()(omni_context* context) const { free_native_bundle(context); }
};

Encoded take_embedding(omni_context* ctx, omni_embed* embedding, double ms_apm) {
    const std::unique_ptr<omni_embed, decltype(&omni_embed_free)> result(embedding, omni_embed_free);
    if (!result || result->n_pos <= 0) throw std::runtime_error("APM returned no audio embedding");
    const auto size = static_cast<std::size_t>(result->n_pos) * audition_n_mmproj_embd(ctx->ctx_audio);
    Encoded input;
    input.embedding.assign(result->embed, result->embed + size);
    input.positions = result->n_pos;
    input.ms_apm = ms_apm;
    return input;
}

std::size_t input_positions(const TokenEmbCache& cache, const Encoded& input) {
    const auto width = static_cast<std::size_t>(cache.width);
    if (input.positions < 0 || input.embedding.size() != static_cast<std::size_t>(input.positions) * width) {
        throw std::runtime_error("APM embedding width does not match the LLM");
    }
    if (!input.user_text.empty() && input.user_text_tokens.empty()) {
        throw std::logic_error("literal user text requires owner-side KV preparation");
    }
    auto positions = input.positions + input.user_text_tokens.size();
    if (input.vision_chunks.empty()) return positions + cache.unit_pos;
    positions += cache.unit_image_pos + cache.image_end_pos;
    for (const auto& chunk : input.vision_chunks) positions += chunk.size() / width;
    const auto tiles = input.vision_chunks.size() - 1;
    if (tiles) positions += tiles * (cache.slice_start_pos + cache.slice_end_pos) + cache.newline_pos;
    return positions;
}

// One V2.6 media sequence for fused prefill, fallback and causal replay.
template<class Marker, class Embedding>
bool visit_media(const TokenEmbCache& cache, Encoded& input, Marker&& mark, Embedding&& append) {
    auto& chunks = input.vision_chunks;
    if (chunks.empty()) {
        if (!mark("<unit>", cache.unit_emb)) return false;
    } else {
        if (!mark("<unit><image>", cache.unit_image_emb) || !append(chunks.front()) ||
            !mark("</image>", cache.image_end_emb)) return false;
        for (std::size_t i = 1; i < chunks.size(); ++i) {
            if (!mark("<slice>", cache.slice_start_emb) || !append(chunks[i]) ||
                !mark("</slice>", cache.slice_end_emb)) return false;
        }
        if (chunks.size() > 1 && !mark("\n", cache.newline_emb)) return false;
    }
    return input.positions == 0 || append(input.embedding);
}

bool append_token_embeddings(std::vector<float>& rows, const llama_model* model, int width,
                             const std::vector<std::int32_t>& tokens) {
    if (tokens.empty()) return true;
    const auto offset = rows.size();
    rows.resize(offset + tokens.size() * width);
    return llama_model_token_embd(model, tokens.data(), static_cast<int>(tokens.size()), rows.data() + offset) == 0;
}

bool append_media_embeddings(std::vector<float>& rows, const TokenEmbCache& cache, Encoded& input,
                             const llama_model* model) {
    const auto append = [&](const std::vector<float>& embedding) {
        rows.insert(rows.end(), embedding.begin(), embedding.end());
        return true;
    };
    return visit_media(cache, input, [&](const char*, const auto& embedding) { return append(embedding); }, append) &&
        append_token_embeddings(rows, model, cache.width, input.user_text_tokens);
}

template<class EncodeImage>
void encode_vision(vision_ctx* vision, Encoded& encoded, int max_slice_nums, EncodeImage&& encode) {
    if (!vision) throw std::invalid_argument("image input requires a loaded VPM");
    const auto slices = max_slice_nums <= 0 ? 1 : max_slice_nums;
    if (slices > OD_MAX_VISION_SLICES) throw std::invalid_argument("max_slice_nums exceeds 9");
    // Projection width was matched to the LLM at load; Encode need not touch ctx_llama.
    const auto width = vision_n_mmproj_embd(vision);
    const auto start = Clock::now();
    vision_set_max_slice_nums(vision, slices);
    auto& chunks = encoded.vision_chunks;
    if (!encode(vision, chunks) || chunks.empty() || std::ranges::any_of(chunks, [&](const auto& chunk) {
            return chunk.empty() || chunk.size() % width != 0;
        })) {
        throw std::runtime_error("VPM failed to encode valid image chunks");
    }
    encoded.ms_vpm = elapsed_ms(start);
}

namespace fs = std::filesystem;
using PromptBundle = omni::flow::Token2Mel::PromptBundle;

struct VoiceFile {
    fs::path path;
    std::uintmax_t size;
    fs::file_time_type mtime;
    bool operator==(const VoiceFile&) const = default;
};

VoiceFile voice_file(const fs::path& input) {
    std::error_code error;
    const auto path = fs::canonical(input, error);
    if (error || !fs::is_regular_file(path, error) || !std::ifstream(path, std::ios::binary)) {
        throw std::runtime_error("voice profile requires readable regular files");
    }
    const auto size = fs::file_size(path, error);
    if (error) throw std::runtime_error("could not determine voice file size");
    const auto mtime = fs::last_write_time(path, error);
    if (error) throw std::runtime_error("could not determine voice file modification time");
    return {path, size, mtime};
}

struct PromptKey {
    enum class Kind { Gguf, Bundle } kind;
    fs::path path;
    std::vector<VoiceFile> files;
    bool operator==(const PromptKey&) const = default;
};

struct VoiceKey {
    VoiceFile wav;
    PromptKey prompt;
    bool operator==(const VoiceKey&) const = default;
};

VoiceKey voice_key(const VoiceProfile& profile, const fs::path& default_prompt) {
    const fs::path wav(profile.reference_audio), gguf(profile.prompt_cache_path), dir(profile.prompt_bundle_dir);
    if (!wav.is_absolute() || (!gguf.empty() && (!gguf.is_absolute() || !dir.empty())) ||
        (!dir.empty() && !dir.is_absolute())) {
        throw std::invalid_argument("expected absolute voice paths and at most one prompt override");
    }
    auto reference = voice_file(wav);
    if (dir.empty()) {
        auto cache = voice_file(gguf.empty() ? default_prompt : gguf);
        return {std::move(reference), {PromptKey::Kind::Gguf, cache.path, {cache}}};
    }
    const auto path = fs::canonical(dir);
    if (!fs::is_directory(path)) throw std::runtime_error("expected a PromptBundle directory");
    return {std::move(reference), {PromptKey::Kind::Bundle, path, {
        voice_file(path / "spk_f32.bin"), voice_file(path / "prompt_tokens_i32.bin"),
        voice_file(path / "prompt_mel_btc_f32.bin")}}};
}

struct PreparedVoice {
    explicit PreparedVoice(VoiceKey fingerprint) : key(std::move(fingerprint)) {}

    VoiceKey key;
    std::vector<float> embedding;
    int positions = 0;
    ApmKvSnapshot apm;
    std::unique_ptr<audition_audio_f32, decltype(&audition_audio_f32_free)> mel{nullptr, audition_audio_f32_free};
    std::optional<PromptBundle> prompt_bundle;
    std::string gguf_load_path;
};

void require_no_prompt_export() {
    const auto* dir = std::getenv("T2W_EXPORT_CACHE_DIR");
    if (dir && *dir) throw std::runtime_error("PromptBundle requires T2W_EXPORT_CACHE_DIR to be unset or empty");
}

PromptBundle load_voice_prompt_bundle(const fs::path& dir, const fs::path& flow_extra) {
    require_no_prompt_export();
    PromptBundle prompt;
    if (!omni::flow::Token2Mel::load_prompt_bundle_dir(dir.string(), prompt)) {
        throw std::runtime_error("invalid Token2Wav PromptBundle");
    }
    // Upstream checks shapes, but ggml_get_rows requires IDs within the model's embedding table.
    ggml_context* meta = nullptr;
    const std::unique_ptr<gguf_context, decltype(&gguf_free)> gguf(
        gguf_init_from_file(flow_extra.c_str(), {true, &meta}), gguf_free);
    const std::unique_ptr<ggml_context, decltype(&ggml_free)> tensors(meta, ggml_free);
    const auto* embedding = meta ? ggml_get_tensor(meta, "input_embedding.weight") : nullptr;
    if (!gguf || !embedding) throw std::runtime_error("Token2Wav token embedding metadata unavailable");
    const auto finite = [](float value) { return std::isfinite(value); };
    if (!std::ranges::all_of(prompt.prompt_tokens_bt, [&](int id) { return id >= 0 && id < embedding->ne[1]; }) ||
        !std::ranges::all_of(prompt.prompt_mel_btc, finite) || !std::ranges::all_of(prompt.spk_bc, finite)) {
        throw std::runtime_error("invalid token or feature in Token2Wav PromptBundle");
    }
    return prompt;
}

void validate_voice_prompt_gguf(const VoiceFile& file) {
    ggml_context* meta = nullptr;
    const std::unique_ptr<gguf_context, decltype(&gguf_free)> gguf(
        gguf_init_from_file(file.path.c_str(), {true, &meta}), gguf_free);
    const std::unique_ptr<ggml_context, decltype(&ggml_free)> tensors(meta, ggml_free);
    if (!gguf || !meta) throw std::runtime_error("invalid Token2Wav prompt cache GGUF");
    const auto ts = gguf_find_key(gguf.get(), "mtmd.prompt_cache.n_timesteps");
    const auto temp = gguf_find_key(gguf.get(), "mtmd.prompt_cache.temperature");
    if ((ts >= 0 && (gguf_get_kv_type(gguf.get(), ts) != GGUF_TYPE_INT32 ||
                     gguf_get_val_i32(gguf.get(), ts) != 5)) ||
        (temp >= 0 && gguf_get_kv_type(gguf.get(), temp) != GGUF_TYPE_FLOAT32)) {
        throw std::runtime_error("incompatible Token2Wav prompt cache metadata (expected 5 steps)");
    }
    // Pinned MiniCPM-o 4.5 cache layout; attention time varies with the prompt.
    // The upstream reader uses typed getters and raw memcpy, then builds graphs from these shapes.
    const auto data = gguf_get_data_offset(gguf.get());
    std::ifstream payload(file.path, std::ios::binary);
    std::array<float, 4096> values;
    const auto check = [&](const char* name, std::array<int64_t, 4> shape) {
        const auto index = gguf_find_tensor(gguf.get(), name);
        const auto* tensor = ggml_get_tensor(meta, name);
        if (index < 0 || !tensor || tensor->type != GGML_TYPE_F32) {
            throw std::runtime_error("missing or incompatible Token2Wav cache tensor");
        }
        for (std::size_t i = 0; i < shape.size(); ++i) {
            if (tensor->ne[i] <= 0 || (shape[i] && tensor->ne[i] != shape[i])) {
                throw std::runtime_error("incompatible Token2Wav cache tensor shape");
            }
        }
        const auto offset = gguf_get_tensor_offset(gguf.get(), index);
        const auto bytes = ggml_nbytes(tensor);
        if (data > file.size || offset > file.size - data || bytes > file.size - data - offset) {
            throw std::runtime_error("truncated Token2Wav cache tensor");
        }
        payload.seekg(static_cast<std::streamoff>(data + offset));
        for (auto left = bytes / sizeof(float); left;) {
            const auto n = std::min(left, values.size());
            if (!payload.read(reinterpret_cast<char*>(values.data()), n * sizeof(float)) ||
                !std::all_of(values.begin(), values.begin() + n, [](float x) { return std::isfinite(x); })) {
                throw std::runtime_error("unreadable or non-finite Token2Wav cache tensor");
            }
            left -= n;
        }
        return tensor->ne[1];
    };
    check("prompt_cache.spk_cb", {192, 1, 1, 1});
    check("prompt_cache.conformer_cnn_cache", {512, 6, 1, 1});
    check("prompt_cache.estimator_cnn_cache", {1024, 2, 80, 2});
    const auto frames = check("prompt_cache.conformer_att_cache", {128, 0, 8, 10});
    check("prompt_cache.estimator_att_cache", {128, frames, 640, 2});
}

void encode_reference(audition_ctx* audio, int threads, PreparedVoice& voice) {
    audition_audio_u8 wav;
    audition_audio_f32* mel = nullptr;
    if (!audition_read_binary_file(voice.key.wav.path.c_str(), &wav.buf) || wav.buf.size() < 12 ||
        !std::equal(wav.buf.begin(), wav.buf.begin() + 4, "RIFF") ||
        !std::equal(wav.buf.begin() + 8, wav.buf.begin() + 12, "WAVE") ||
        !audition_audio_preprocess(audio, &wav, &mel)) {
        throw std::runtime_error("failed to preprocess the reference WAV");
    }
    voice.mel.reset(mel);
    voice.positions = audition_n_output_tokens(audio, mel);
    if (voice.positions <= 0) throw std::runtime_error("reference voice produced no APM positions");
    voice.embedding.resize(static_cast<std::size_t>(voice.positions) * audition_n_mmproj_embd(audio));
    audition_whisper_clear_kv_cache(audio);
    struct ClearApm {
        audition_ctx* ctx;
        ~ClearApm() { audition_whisper_clear_kv_cache(ctx); }
    } clear{audio};
    if (!audition_audio_encode(audio, threads, mel, voice.embedding.data()) ||
        !std::ranges::all_of(voice.embedding, [](float x) { return std::isfinite(x); })) {
        throw std::runtime_error("failed to encode the reference voice");
    }
    apm_save_kv_snapshot(audio, mel->nx / 2, voice.apm);
}

} // namespace

struct ModelBundle::Impl {
    std::unique_ptr<omni_context, FreeContext> context;
    std::string vision_model_path;
    fs::path default_prompt;
    std::list<PreparedVoice> voices; // MRU first, including the active voice
    std::uint64_t prompt_revision = 0;
    std::string primed_gguf_path;
    std::string cached_prompt;
    std::vector<std::uint8_t> cached_llm_kv;
    TokenEmbCache token_embs;
    int cached_n_keep = 0;
    int cached_n_past = 0;
    int threads;
    std::atomic_bool leased{false};
    bool t2w_needs_prompt = false;

    std::string fresh_gguf_load_path(const fs::path& canonical) {
        // The pinned overlay keys its one decoded GGUF by path spelling alone.
        // Give new file revisions distinct spellings of the same read-only path.
        std::string path;
        do {
            path = "/";
            for (auto revision = ++prompt_revision; revision; revision >>= 1) {
                path += revision & 1 ? ".//" : "./";
            }
            path += canonical.relative_path().string();
            // Bundle startup used the caller's original path, not a revision spelling.
        } while (path == default_prompt.string());
        return path;
    }

    void start_voice_prompt(const PreparedVoice& voice) {
        auto& t2w = context->token2wav_session->t2w;
        if (voice.prompt_bundle) {
            require_no_prompt_export();
            primed_gguf_path.clear();
            if (t2w.start_stream_with_prompt(*voice.prompt_bundle, 5, 1.0f)) return;
        } else {
            if (primed_gguf_path != voice.gguf_load_path) {
                // The overlay reuses the stream graph; different prompt cache lengths need a rebuild.
                t2w.reset_stream();
                primed_gguf_path.clear();
            }
            if (t2w.start_stream_with_prompt_cache_gguf(voice.gguf_load_path, 5, 1.0f)) {
                primed_gguf_path = voice.gguf_load_path;
                return;
            }
            primed_gguf_path.clear();
        }
        throw std::runtime_error("Token2Wav could not start from the voice prompt");
    }

    bool set_vision_loaded(bool enabled) {
        if ((context->ctx_vision != nullptr) == enabled) return false;
        if (enabled) load_native_vision(context.get(), vision_model_path);
        else unload_native_vision(context.get());
        return true;
    }
};

ModelBundle::ModelBundle(const BundleConfig& config) : ModelBundle(config, {}) {}

ModelBundle::ModelBundle(const BundleConfig& config, const BundleProgress& progress) : impl_(std::make_shared<Impl>()) {
    if (config.n_ctx <= 0 || config.n_threads <= 0) {
        throw std::invalid_argument("n_ctx and n_threads must be positive");
    }
    impl_->threads = config.n_threads;
    impl_->vision_model_path = config.vision_model;
    impl_->context.reset(load_native_bundle(config, progress));
    auto* ctx = impl_->context.get();
    if (!ctx || !ctx->ctx_tts_llama || !ctx->token2wav_initialized || ctx->use_python_token2wav) {
        throw std::runtime_error("native LLM/APM/TTS/Token2Wav initialization failed; see upstream log");
    }
    if (ctx->special_token_listen < 0 || ctx->special_token_unit_end < 0 ||
        (ctx->special_token_turn_eos < 0 && ctx->special_token_eos < 0)) {
        throw std::runtime_error("LLM is missing required duplex Listen or turn/unit-end token");
    }
    impl_->default_prompt = fs::path(ctx->token2wav_model_dir) / "prompt_cache.gguf";
    if (audition_n_mmproj_embd(ctx->ctx_audio) != llama_model_n_embd(llama_get_model(ctx->ctx_llama))) {
        throw std::runtime_error("APM projection width does not match the LLM");
    }
    progress.report(BundleProgress::Stage::WarmingUp, config.enable_vision);
    if (!tts_condition_graph_init(ctx)) {
        throw std::runtime_error("failed to initialize the TTS condition graph");
    }
    auto& voice = impl_->voices.emplace_front(voice_key({fs::absolute(config.voice).string(), {}, {}},
                                                        impl_->default_prompt));
    voice.gguf_load_path = impl_->default_prompt.string();
    impl_->primed_gguf_path = voice.gguf_load_path;
    encode_reference(ctx->ctx_audio, impl_->threads, voice);
    load_token_emb_cache(ctx, impl_->token_embs);
}

ModelBundle::~ModelBundle() = default;

namespace {
struct IdleLease {
    explicit IdleLease(std::atomic_bool& flag) : leased(flag) {
        if (leased.exchange(true, std::memory_order_acquire)) {
            throw std::logic_error("ModelBundle already has an active DuplexSession");
        }
    }
    ~IdleLease() { leased.store(false, std::memory_order_release); }
    std::atomic_bool& leased;
};
} // namespace

bool ModelBundle::set_voice(const VoiceProfile& profile) {
    auto& b = *impl_;
    const IdleLease lease(b.leased);
    auto key = voice_key(profile, b.default_prompt);
    if (key.prompt.kind == PromptKey::Kind::Bundle) require_no_prompt_export();
    auto hit = std::ranges::find(b.voices, key, &PreparedVoice::key);
    if (hit == b.voices.begin()) return false;
    if (hit != b.voices.end()) {
        b.voices.splice(b.voices.begin(), b.voices, hit);
    } else {
        // Allocate the LRU node before touching either native stream. Commit is a noexcept splice.
        std::list<PreparedVoice> candidate;
        auto& voice = candidate.emplace_front(std::move(key));
        const auto& prompt = voice.key.prompt;
        const auto known = std::ranges::find_if(b.voices, [&](const auto& entry) { return entry.key.prompt == prompt; });
        if (known != b.voices.end()) {
            voice.prompt_bundle = known->prompt_bundle;
            voice.gguf_load_path = known->gguf_load_path;
        } else if (prompt.kind == PromptKey::Kind::Bundle) {
            voice.prompt_bundle = load_voice_prompt_bundle(prompt.path, b.default_prompt.parent_path() / "flow_extra.gguf");
        } else {
            validate_voice_prompt_gguf(prompt.files.front());
            voice.gguf_load_path = b.fresh_gguf_load_path(prompt.path);
        }
        encode_reference(b.context->ctx_audio, b.threads, voice);
        if (known == b.voices.end()) {
            // A trial can reset the current native stream. On failure the old source
            // stays selected and is re-primed on demand; neither APM nor LLM snapshots change.
            b.t2w_needs_prompt = true;
            b.start_voice_prompt(voice);
        }
        if (voice_key(profile, b.default_prompt) != voice.key) {
            throw std::runtime_error("voice profile files changed during preparation");
        }
        b.voices.splice(b.voices.begin(), candidate);
        constexpr std::size_t cache_capacity = 4;
        if (b.voices.size() > cache_capacity) b.voices.pop_back();
    }
    b.t2w_needs_prompt = true;
    b.cached_llm_kv.clear();
    return true;
}

bool ModelBundle::set_vision_loaded(bool enabled) {
    const IdleLease lease(impl_->leased);
    return impl_->set_vision_loaded(enabled);
}

bool ModelBundle::vision_loaded() const { return impl_->context->ctx_vision != nullptr; }

struct DuplexSession::Impl {
    struct ReplayUnit {
        std::uint64_t seq, epoch;
        Encoded input;
        std::vector<ReplayToken> body;
        std::vector<std::int32_t> tail;
        std::optional<std::int32_t> sampled_tail;
        int begin, end;
        bool listen, closes_turn, speculative, stale;
        PlaybackProgress playback;
        bool settled = false;

        std::uint32_t text_tokens() const {
            return static_cast<std::uint32_t>(std::ranges::count(body, true, &ReplayToken::text));
        }
        bool fully_played() const {
            return playback.final && playback.emitted_frames && playback.played_frames == playback.emitted_frames;
        }
    };

    std::shared_ptr<ModelBundle::Impl> bundle;
    bool streaming;
    std::uint64_t epoch = 1;
    int tts_part = 0;
    bool t2w_needs_prompt;
    std::vector<std::int32_t> pending = std::vector<std::int32_t>(lookahead, silence_token);
    std::vector<std::int32_t> deferred_tail;
    std::deque<ReplayUnit> units;
    KvWriterFence fence;
    std::uint64_t interrupt_epoch = 0, rolled_back_units = 0, rolled_back_tokens = 0;
    struct TailPlayback { std::uint64_t seq, epoch; PlaybackProgress progress; };
    std::optional<TailPlayback> eof_playback;

    Impl(std::shared_ptr<ModelBundle::Impl> loaded, bool stream)
        : bundle(std::move(loaded)), streaming(stream) {
        if (bundle->leased.exchange(true, std::memory_order_acquire)) {
            throw std::logic_error("ModelBundle already has an active DuplexSession");
        }
        t2w_needs_prompt = bundle->t2w_needs_prompt;
    }

    ~Impl() {
        clear_native_session(context());
        bundle->t2w_needs_prompt = true;
        bundle->leased.store(false, std::memory_order_release);
    }

    omni_context* context() const { return bundle->context.get(); }
    bool prefill_input(Encoded& input);
    bool prefill_replay_batch(std::size_t first);
    void flush_tail();
    void rebuild_suffix(std::size_t first, int rollback_pos);
    PlaybackProgress* find_playback(std::uint64_t seq, std::uint64_t e) {
        if (eof_playback && eof_playback->seq == seq && eof_playback->epoch == e) return &eof_playback->progress;
        const auto found = std::ranges::find(units, seq, &ReplayUnit::seq);
        return found != units.end() && found->epoch == e ? &found->playback : nullptr;
    }
};

DuplexSession::DuplexSession(ModelBundle& bundle, const SessionConfig& config) {
    if (config.startup_listen < 0 || config.system_prompt.find('\0') != std::string::npos) {
        throw std::invalid_argument("invalid startup_listen or system_prompt");
    }
    if (!std::isfinite(config.listen_prob_scale) ||
        config.listen_prob_scale < 0.0f || config.listen_prob_scale > max_listen_prob_scale) {
        throw std::invalid_argument("invalid listen_prob_scale");
    }
    if (config.max_new_speak_tokens_per_chunk < 1 ||
        config.max_new_speak_tokens_per_chunk > max_speak_tokens_per_chunk) {
        throw std::invalid_argument("invalid max_new_speak_tokens_per_chunk");
    }
    if (!std::isfinite(config.llm_temperature) || config.llm_temperature < 0.0f ||
        config.llm_temperature > max_sampling_temperature ||
        !std::isfinite(config.tts_temperature) || config.tts_temperature < 0.0f ||
        config.tts_temperature > max_sampling_temperature) {
        throw std::invalid_argument("invalid sampling temperature");
    }
    impl_ = std::make_unique<Impl>(bundle.impl_, config.streaming);
    auto* ctx = impl_->context();
    configure_native_session(ctx, config);
    if (config.sliding_window) {
        ctx->sliding_window_config.mode = staged_window_mode;
    }
    // Reference audio also seeds the streaming APM. Restore that state via
    // snapshot when available, falling back to re-encoding cached mel.
    auto& b = *bundle.impl_;
    auto& voice = b.voices.front();
    if (!apm_restore_kv_snapshot(ctx->ctx_audio, voice.apm)) {
        audition_whisper_clear_kv_cache(ctx->ctx_audio);
        std::vector<float> scratch(voice.embedding.size());
        if (!audition_audio_encode(ctx->ctx_audio, b.threads, voice.mel.get(), scratch.data())) {
            throw std::runtime_error("failed to encode the reference voice");
        }
        apm_save_kv_snapshot(ctx->ctx_audio, voice.mel->nx / 2, voice.apm);
    }

    bool restored = false;
    if (!b.cached_llm_kv.empty() && b.cached_prompt == config.system_prompt) {
        const auto copied = llama_state_seq_set_data(ctx->ctx_llama, b.cached_llm_kv.data(), b.cached_llm_kv.size(), 0);
        if (copied > 0) {
            ctx->n_keep = b.cached_n_keep;
            ctx->n_past = b.cached_n_past;
            restored = true;
        }
    }
    if (!restored) {
        // Session teardown clears physical KV, not the native position counters.
        // A new voice or system prompt must prefill from a truly empty sequence.
        llama_memory_clear(llama_get_memory(ctx->ctx_llama), /*data=*/false);
        ctx->n_past = ctx->n_keep = 0;
        const auto system = "<|im_start|>system\n" + config.system_prompt + "\n<|audio_start|>";
        if (!llm_prefill_text(ctx, system.c_str()) ||
            !llm_prefill_embeddings(ctx, voice.embedding.data(), voice.positions) ||
            !llm_prefill_text(ctx, "<|audio_end|><|im_end|>\n")) {
            throw std::runtime_error("failed to prefill duplex system prompt and voice");
        }
        // Preserve the same system/user boundary as the pinned duplex template.
        ctx->n_keep = ctx->n_past;
        if (!llm_prefill_text(ctx, "<|im_start|>user\n")) {
            throw std::runtime_error("failed to prefill duplex user prefix");
        }
        llama_synchronize(ctx->ctx_llama);
        const std::size_t state_size = llama_state_seq_get_size(ctx->ctx_llama, 0);
        if (state_size > 0) {
            std::vector<std::uint8_t> state(state_size);
            const std::size_t written = llama_state_seq_get_data(ctx->ctx_llama, state.data(), state.size(), 0);
            if (written > 0) {
                state.resize(written);
                b.cached_prompt = config.system_prompt;
                b.cached_llm_kv = std::move(state);
                b.cached_n_keep = ctx->n_keep;
                b.cached_n_past = ctx->n_past;
            }
        }
    }
    sliding_window_register_system_prompt(ctx);
    llama_synchronize(ctx->ctx_llama);
    if (config.sliding_window) {
        const auto capacity = static_cast<int>(llama_n_ctx_seq(ctx->ctx_llama));
        const auto [high, low] = *config.sliding_window;
        auto& window = ctx->sliding_window_config;
        const bool automatic = high == 0 && low == 0;
        window.high_water_tokens = automatic ? capacity - 256 : high;
        window.low_water_tokens = automatic ? window.high_water_tokens - 512 : low;
        if (window.low_water_tokens < ctx->system_preserve_length ||
            window.low_water_tokens >= window.high_water_tokens ||
            window.high_water_tokens >= capacity - unit_control_reserve) {
            throw std::invalid_argument("KV watermarks must satisfy system prefix <= low < high and leave space for a unit");
        }
    }
}

DuplexSession::~DuplexSession() = default;

int DuplexSession::kv_system_tokens() const { return impl_->context()->system_preserve_length; }

bool DuplexSession::open_turn(std::uint64_t epoch) const {
    return impl_->streaming && impl_->epoch == epoch && impl_->tts_part != 0;
}

void DuplexSession::enter_epoch(std::uint64_t epoch) {
    if (impl_->epoch == epoch) return;
    // Only the serialized inference worker mutates device state, after any
    // prior-epoch call has returned. LLM KV recovery has its own writer fence.
    impl_->t2w_needs_prompt = true;
    impl_->pending.assign(lookahead, silence_token);
    impl_->tts_part = 0;
    impl_->epoch = epoch;
}

Encoded DuplexSession::encode(const FileUnit& input) {
    if (input.wav.empty() && input.image.empty() && input.user_text.empty()) {
        throw std::invalid_argument("empty media unit");
    }
    auto* ctx = impl_->context();
    // The locked APM graph compute synchronizes its scheduler before the
    // embedding is read back. Copy out of upstream-owned storage.
    const auto threads = impl_->bundle->threads;
    Encoded encoded;
    if (!input.wav.empty()) {
        const auto apm_start = Clock::now();
        auto* audio_embed = omni_audio_embed_make_with_filename(ctx->ctx_audio, threads, input.wav);
        encoded = take_embedding(ctx, audio_embed, elapsed_ms(apm_start));
    }
    if (!input.image.empty()) {
        encode_vision(ctx->ctx_vision, encoded, input.max_slice_nums, [&](auto* vision, auto& chunks) {
            return omni_image_embed_make_chunks_with_filename(vision, threads, input.image, chunks);
        });
    }
    encoded.user_text = input.user_text;
    return encoded;
}

Encoded DuplexSession::encode(const std::vector<std::int16_t>& input, const std::vector<std::uint8_t>& image_bytes,
                              int max_slice_nums, std::string user_text) {
    if (input.empty() && image_bytes.empty() && user_text.empty()) throw std::invalid_argument("empty media unit");
    auto* ctx = impl_->context();
    const auto threads = impl_->bundle->threads;
    Encoded encoded;
    if (!input.empty()) {
        audition_audio_u8 wav;
        auto& bytes = wav.buf;
        bytes.reserve(44 + input.size() * 2);
        const auto tag = [&](const char* s) { bytes.insert(bytes.end(), s, s + 4); };
        const auto le = [&](std::uint32_t v, int n) {
            for (int i = 0; i < n; ++i) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        };
        const auto size = static_cast<std::uint32_t>(input.size() * 2);
        tag("RIFF"); le(36 + size, 4); tag("WAVE"); tag("fmt ");
        le(16, 4); le(1, 2); le(1, 2); le(capture_rate, 4); le(2 * capture_rate, 4); le(2, 2); le(16, 2);
        tag("data"); le(size, 4);
        for (const auto sample : input) le(static_cast<std::uint16_t>(sample), 2);
        const auto apm_start = Clock::now();
        auto* audio_embed = omni_audio_embed_make_with_bytes(ctx->ctx_audio, threads, &wav);
        encoded = take_embedding(ctx, audio_embed, elapsed_ms(apm_start));
    }
    if (!image_bytes.empty()) {
        encode_vision(ctx->ctx_vision, encoded, max_slice_nums, [&](auto* vision, auto& chunks) {
            return omni_image_embed_make_chunks_with_bytes(vision, threads, image_bytes.data(), image_bytes.size(), chunks);
        });
    }
    encoded.user_text = std::move(user_text);
    return encoded;
}

bool DuplexSession::set_vision_loaded(bool enabled) { return impl_->bundle->set_vision_loaded(enabled); }
bool DuplexSession::vision_loaded() const { return impl_->context()->ctx_vision != nullptr; }

void DuplexSession::set_listen_prob_scale(float scale) {
    if (!(scale >= 0 && scale <= max_listen_prob_scale)) throw std::invalid_argument("invalid listen_prob_scale");
    impl_->context()->listen_prob_scale = scale;
}

bool DuplexSession::Impl::prefill_input(Encoded& input) {
    auto* ctx = context();
    const auto& cache = bundle->token_embs;
    const auto* model = llama_get_model(ctx->ctx_llama);
    const auto width = cache.width;
    const bool can_fuse = cache.valid() && std::ranges::all_of(deferred_tail, [&](std::int32_t tok) {
        return cache.token_embs.contains(tok);
    });
    if (can_fuse) {
        std::vector<float> fused;
        fused.reserve((deferred_tail.size() + input_positions(cache, input)) * width);
        for (const std::int32_t tok : deferred_tail) {
            const auto& row = cache.token_embs.at(tok);
            fused.insert(fused.end(), row.begin(), row.end());
        }
        if (append_media_embeddings(fused, cache, input, model)) {
            return llm_prefill_embeddings(ctx, fused.data(), static_cast<int>(fused.size() / width));
        }
    }
    const auto marker = [&](const char* text, const auto&) { return llm_prefill_text(ctx, text); };
    const auto embedding = [&](auto& rows) {
        return llm_prefill_embeddings(ctx, rows.data(), static_cast<int>(rows.size() / width));
    };
    return llm_prefill_tokens(ctx, deferred_tail) && visit_media(cache, input, marker, embedding) &&
        llm_prefill_tokens(ctx, input.user_text_tokens);
}

Decoded DuplexSession::decode(Encoded& input, bool last_input, UnitFlags flags) {
    auto* ctx = impl_->context();
    const int prev_tail_n = static_cast<int>(impl_->deferred_tail.size());
    const int n_past_before = ctx->n_past;
    const bool sliding = ctx->sliding_window_config.mode == staged_window_mode;
    const auto positions = input_positions(impl_->bundle->token_embs, input);
    if (sliding) {
        const auto needed = unit_control_reserve + prev_tail_n + positions;
        if (needed + ctx->n_past > llama_n_ctx_seq(ctx->ctx_llama)) {
            throw std::runtime_error("unit exceeds the reserved LLM KV space");
        }
        sliding_window_register_unit_start(ctx);
    }
    const auto prefill_start = Clock::now();
    const bool prefix_ok = impl_->prefill_input(input);
    if (prefix_ok) {
        impl_->deferred_tail.clear();
        if (sliding && prev_tail_n > 0) {
            ctx->unit_history.back().length += prev_tail_n;
            ctx->pending_unit_start_cache_len = n_past_before + prev_tail_n;
        }
    }
    Decoded decoded;
    decoded.ms_llm_prefill = elapsed_ms(prefill_start);
    bool eos = false;
    const auto decode_start = Clock::now();
    const bool ok = prefix_ok
        && llm_decode(ctx, decoded, eos, flags.force_listen, impl_->deferred_tail);
    llama_synchronize(ctx->ctx_llama);
    decoded.ms_llm_decode = elapsed_ms(decode_start);
    if (!ok) throw std::runtime_error("duplex LLM prefill or decode failed");

    decoded.listen = ctx->ended_with_listen.load();
    const bool ongoing = impl_->streaming && impl_->tts_part != 0;
    decoded.speaks = !decoded.conditions.empty() || ongoing;
    decoded.finish_turn = decoded.speaks && (!impl_->streaming || decoded.listen || eos || last_input);
    if (sliding) {
        const char* type = !input.vision_chunks.empty() ? "omni" : (input.positions > 0 ? "audio" : "text");
        sliding_window_register_unit_end(ctx, type, {}, decoded.listen);
        if (decoded.finish_turn) ++ctx->current_turn_id;
    }
    return decoded;
}

void DuplexSession::begin_llm() {
    if (!impl_->fence.submit()) throw std::logic_error("LLM dispatch before KV recovery or writer retirement");
}

void DuplexSession::invalidate_llm() noexcept {
    auto& f = impl_->fence;
    if (f.writer().active && f.state() == KvRecovery::Ready) f.invalidate();
}

bool DuplexSession::retire_llm(std::uint64_t unit, std::uint64_t epoch, Encoded&& input, Decoded& result) {
    const bool live = impl_->fence.finish();
    auto* ctx = impl_->context();
    if (ctx->sliding_window_config.mode == staged_window_mode) {
        const int begin = ctx->n_past - ctx->unit_history.back().length;
        if (!impl_->units.empty()) impl_->units.back().end = begin;
        // The worker wrote physical rows, but a stale result is not a commit.
        // Save its accepted input for replay; none of its output can escape.
        const bool speculative = !result.listen || !result.kv_body.empty();
        impl_->units.push_back({unit, epoch, std::move(input), std::move(result.kv_body), impl_->deferred_tail,
            result.sampled_tail, begin, ctx->n_past, result.listen, result.finish_turn, speculative, !live, {}});
    }
    return live;
}

void DuplexSession::rollback_unheard(std::uint64_t new_epoch) noexcept {
    impl_->interrupt_epoch = new_epoch;
    const bool unheard = std::ranges::any_of(impl_->units, [&](const auto& u) {
        return u.epoch < new_epoch && !u.settled && u.speculative && !u.fully_played();
    });
    if (unheard && impl_->fence.state() == KvRecovery::Ready) impl_->fence.invalidate();
    invalidate_llm();
}

void DuplexSession::Impl::flush_tail() {
    if (deferred_tail.empty()) return;
    auto* ctx = context();
    if (!llm_prefill_tokens(ctx, deferred_tail)) throw std::runtime_error("failed to flush LLM unit tail");
    llama_synchronize(ctx->ctx_llama);
    ctx->unit_history.back().length += static_cast<int>(deferred_tail.size());
    units.back().end = ctx->n_past;
    deferred_tail.clear();
}

bool DuplexSession::Impl::prefill_replay_batch(std::size_t first) {
    auto* ctx = context();
    const auto& cache = bundle->token_embs;
    const auto* model = llama_get_model(ctx->ctx_llama);
    const int width = llama_model_n_embd(model);
    if (!cache.valid() || cache.width != width) return false;

    // llama batches are all-token or all-embedding. Materialize input rows
    // from token IDs, *not* old KV rows, so one causal prefill can cover many
    // units without a Metal dispatch per tiny text/media segment.
    const int start = ctx->n_past;
    std::vector<float> rows;
    std::vector<std::int32_t> tokens;
    for (std::size_t i = first; i < units.size(); ++i) {
        auto& u = units[i];
        u.begin = start + static_cast<int>(rows.size() / width);
        if (!append_media_embeddings(rows, cache, u.input, model)) return false;
        tokens.clear();
        for (const auto& token : u.body) tokens.push_back(token.id);
        tokens.insert(tokens.end(), u.tail.begin(), u.tail.end());
        if (!append_token_embeddings(rows, model, width, tokens)) return false;
        u.end = start + static_cast<int>(rows.size() / width);
    }
    const int positions = static_cast<int>(rows.size() / width);
    if (positions && !llm_prefill_embeddings(ctx, rows.data(), positions)) {
        throw std::runtime_error("batched LLM causal KV replay failed");
    }
    return true;
}

void DuplexSession::Impl::rebuild_suffix(std::size_t first, int rollback_pos) {
    if (!fence.replayable()) throw std::logic_error("KV rebuild attempted without a writer fence");
    auto* ctx = context();
    llama_synchronize(ctx->ctx_llama);
    if (rollback_pos < ctx->system_preserve_length || rollback_pos > ctx->n_past ||
        !llama_memory_seq_rm(llama_get_memory(ctx->ctx_llama), 0, rollback_pos, -1)) {
        throw std::runtime_error("LLM KV suffix truncation failed");
    }
    ctx->n_past = rollback_pos;
    deferred_tail.clear();
    auto& history = ctx->unit_history;
    int turn = first < units.size() ? history[first].turn_id : ctx->current_turn_id;
    const bool batched = prefill_replay_batch(first);
    for (std::size_t i = first; i < units.size(); ++i) {
        auto& u = units[i];
        auto& entry = history[i];
        if (!batched) {
            u.begin = ctx->n_past;
            std::vector<std::int32_t> body;
            body.reserve(u.body.size() + u.tail.size());
            for (const auto& token : u.body) body.push_back(token.id);
            body.insert(body.end(), u.tail.begin(), u.tail.end());
            if (!prefill_input(u.input) || !llm_prefill_tokens(ctx, body)) {
                throw std::runtime_error("LLM causal KV replay failed");
            }
            u.end = ctx->n_past;
        }
        entry.length = u.end - u.begin;
        entry.is_listen = u.listen;
        entry.turn_id = turn;
        if (u.closes_turn) ++turn;
    }
    ctx->current_turn_id = turn;
    ctx->ended_with_listen = !units.empty() && units.back().listen;
    ctx->slide_last_was_listen = units.empty() || units.back().listen;
    ctx->current_turn_ended = units.empty() || units.back().closes_turn || units.back().listen;
    // Drop sampler state from invalidated/forgotten outputs as well as KV.
    common_sampler_reset(ctx->ctx_sampler);
    for (const auto& u : units) {
        for (const auto& token : u.body) {
            if (token.sampled) common_sampler_accept(ctx->ctx_sampler, token.id, true);
        }
        if (u.sampled_tail) common_sampler_accept(ctx->ctx_sampler, *u.sampled_tail, true);
    }
    llama_synchronize(ctx->ctx_llama);
    fence.replayed();
}

void DuplexSession::recover_kv() {
    if (!impl_->fence.replayable()) return;
    auto* ctx = impl_->context();
    auto& units = impl_->units;
    auto first = units.size();
    for (std::size_t i = 0; i < units.size(); ++i) {
        auto& u = units[i];
        if (!u.stale && (u.settled || u.epoch >= impl_->interrupt_epoch || !u.speculative)) continue;
        u.settled = true;
        if (!u.stale && u.fully_played()) continue;
        first = std::min(first, i);
        const auto total = u.text_tokens();
        auto keep = u.stale ? 0u : u.playback.heard_prefix(total);
        if (u.speculative) {
            ++impl_->rolled_back_units;
            impl_->rolled_back_tokens += total - keep;
        }
        if (keep) {
            auto end = u.body.begin();
            while (keep) if ((end++)->text) --keep;
            u.body.erase(end, u.body.end());
        } else {
            u.body.clear();
        }
        u.listen = u.body.empty();
        u.closes_turn = true;
        u.stale = false;
        const auto end = u.listen ? ctx->special_token_listen :
            (ctx->special_token_turn_eos >= 0 ? ctx->special_token_turn_eos : ctx->special_token_eos);
        u.sampled_tail = end;
        u.tail = {end, ctx->special_token_unit_end};
    }
    if (first < units.size()) impl_->rebuild_suffix(first, units[first].begin);
    else impl_->fence.replayed();
    kv_status(); // Recovery is complete only at a consistent physical checkpoint.
}

std::optional<KvTelemetry> DuplexSession::maintain_kv() { return maintain_kv(nullptr); }

std::optional<KvTelemetry> DuplexSession::prepare_input_kv(Encoded& input, std::optional<KvTelemetry>* before_slide) {
    if (impl_->fence.writer().active) throw std::logic_error("input preparation while an LLM writer is active");
    auto* ctx = impl_->context();
    if (!input.user_text.empty() && input.user_text_tokens.empty()) {
        llm_tokenize_literal(ctx, input.user_text, input.user_text_tokens);
        if (input.user_text_tokens.empty()) throw std::invalid_argument("user text tokenized to an empty sequence");
    }
    recover_kv();
    const auto& window = ctx->sliding_window_config;
    if (window.mode != staged_window_mode) return std::nullopt;

    const auto capacity = static_cast<int>(llama_n_ctx_seq(ctx->ctx_llama));
    const auto needed = unit_control_reserve + impl_->deferred_tail.size() + input_positions(impl_->bundle->token_embs, input);
    if (needed > static_cast<std::size_t>(capacity - ctx->system_preserve_length)) {
        throw std::runtime_error("unit exceeds LLM KV capacity after the preserved system prefix");
    }
    const int available = capacity - static_cast<int>(needed);
    if (ctx->n_past <= available) return std::nullopt;
    return slide_kv(std::min(window.low_water_tokens, available), before_slide);
}

std::optional<KvTelemetry> DuplexSession::maintain_kv(std::optional<KvTelemetry>* before_slide) {
    if (impl_->fence.writer().active) throw std::logic_error("KV maintenance while an LLM writer is active");
    recover_kv();
    auto* ctx = impl_->context();
    const auto& window = ctx->sliding_window_config;
    if (window.mode != staged_window_mode) return std::nullopt;
    if (ctx->n_past + static_cast<int>(impl_->deferred_tail.size()) > window.high_water_tokens) {
        return slide_kv(window.low_water_tokens, before_slide);
    }
    return kv_status();
}

std::optional<KvTelemetry> DuplexSession::slide_kv(int target, std::optional<KvTelemetry>* before_slide) {
    auto* ctx = impl_->context();
    impl_->flush_tail();
    if (before_slide) *before_slide = kv_status();
    auto& history = ctx->unit_history;
    int remaining = ctx->n_past;
    int turns = 0, fallbacks = 0;
    std::size_t drop = 0;
    // Same turn-first/then-unit eviction policy as sliding_window_enforce.
    // Its physical seq_add would preserve causal attention to forgotten
    // context; staged KV instead projects surviving units from the prefix.
    while (remaining > target && drop < history.size()) {
        const int turn = history[drop].turn_id;
        if (turn < ctx->current_turn_id) {
            ++turns;
            do { remaining -= history[drop++].length; }
            while (drop < history.size() && history[drop].turn_id == turn);
        } else {
            ++fallbacks;
            remaining -= history[drop++].length;
        }
    }
    if (!drop || remaining > target) throw std::runtime_error("KV prune could not reach target");
    impl_->fence.invalidate();
    ctx->total_dropped_tokens += ctx->n_past - remaining;
    ctx->total_dropped_units += static_cast<int>(drop);
    ctx->total_dropped_turns += turns;
    ctx->total_unit_fallbacks += fallbacks;
    ++ctx->sliding_event_count;
    history.erase(history.begin(), history.begin() + drop);
    impl_->units.erase(impl_->units.begin(), impl_->units.begin() + drop);
    impl_->rebuild_suffix(0, ctx->system_preserve_length);
    if (ctx->n_past != remaining) throw std::runtime_error("causal KV prune changed surviving unit lengths");
    return kv_status();
}

std::optional<KvTelemetry> DuplexSession::kv_status() const {
    auto* ctx = impl_->context();
    if (ctx->sliding_window_config.mode != staged_window_mode || impl_->fence.state() != KvRecovery::Ready ||
        impl_->fence.writer().active) return std::nullopt;
    const auto memory = llama_get_memory(ctx->ctx_llama);
    const auto used = llama_memory_seq_pos_max(memory, 0) + 1;
    int accounted = ctx->system_preserve_length;
    if (ctx->unit_history.size() != impl_->units.size()) throw std::runtime_error("KV replay ledger lost a unit");
    for (std::size_t i = 0; i < impl_->units.size(); ++i) {
        const auto& u = impl_->units[i];
        if (u.begin != accounted || u.end != accounted + ctx->unit_history[i].length) {
            throw std::runtime_error("KV replay unit boundaries disagree with native history");
        }
        accounted = u.end;
    }
    if (used != ctx->n_past || used != accounted || llama_memory_seq_pos_min(memory, 0) != 0) {
        throw std::runtime_error("LLM KV positions no longer agree with the preserved prefix and unit ledger");
    }
    return KvTelemetry{used, static_cast<int>(llama_n_ctx_seq(ctx->ctx_llama)), ctx->system_preserve_length,
                       ctx->total_dropped_turns, ctx->total_dropped_units, impl_->fence.revision(),
                       impl_->rolled_back_units, impl_->rolled_back_tokens};
}

void DuplexSession::pcm_delivered(std::uint64_t unit, std::uint64_t epoch, std::size_t frames, bool output_only) {
    if (output_only) impl_->eof_playback = Impl::TailPlayback{unit, epoch, {}};
    auto* playback = impl_->find_playback(unit, epoch);
    if (!playback) return; // The unit may have already aged out of the live KV window.
    if (playback->final || frames > std::numeric_limits<std::uint32_t>::max()) {
        throw std::logic_error("unexpected PCM delivery for a completed unit");
    }
    // T2W publishes one PCM payload per unit. The wire `final` bit marks
    // the end of the *turn*, not the end of this unit's frame interval.
    playback->emitted_frames = static_cast<std::uint32_t>(frames);
    playback->final = true;
}

bool DuplexSession::ack_playback(std::uint64_t unit, std::uint64_t epoch, std::uint64_t frames) {
    if (epoch < impl_->interrupt_epoch) return false;
    auto* playback = impl_->find_playback(unit, epoch);
    if (!playback) return false;
    if (frames > playback->played_frames && std::ranges::any_of(impl_->units, [&](const auto& earlier) {
        return earlier.seq < unit && earlier.epoch == epoch && earlier.playback.emitted_frames && !earlier.fully_played();
    })) return false;
    return playback->acknowledge(frames);
}

Tokens DuplexSession::synthesize(Decoded& input) {
    auto* ctx = impl_->context();
    const auto tts_start = Clock::now();
    Tokens tokens{{}, input.finish_turn};
    const auto parts = input.conditions.empty() && input.finish_turn ? 1 : input.conditions.size();
    for (std::size_t n = 0; n < parts; ++n) {
        std::vector<float> merged;
        int width = llama_model_n_embd(llama_get_model(ctx->ctx_tts_llama));
        int count = 0;
        if (n < input.conditions.size()) {
            const auto& condition = input.conditions[n];
            count = static_cast<int>(condition.ids.size());
            if (!tts_condition_graph_forward(ctx, condition.ids.data(), condition.hidden.data(), count,
                                             condition.width, merged, width)) {
                throw std::runtime_error("TTS condition graph failed");
            }
        }
        std::vector<std::int32_t> piece;
        const bool final = input.finish_turn && n + 1 == parts;
        const bool ok = tts_sample(ctx, merged, count, width, impl_->tts_part, piece, final);
        if (!ok || (piece.empty() && !final)) {
            throw std::runtime_error("TTS sampling failed or ended before the turn boundary");
        }
        ++impl_->tts_part;
        tokens.values.insert(tokens.values.end(), piece.begin(), piece.end());
    }
    llama_synchronize(ctx->ctx_tts_llama);
    if (tokens.final) impl_->tts_part = 0;
    tokens.ms_tts = elapsed_ms(tts_start);
    return tokens;
}

Pcm DuplexSession::waveform(const Tokens& input, std::atomic_bool* vocoder_started) {
    Token2WavTimings timings;
    struct Signal {
        Signal(std::atomic_bool* active, Token2WavTimings* t) {
            cpu_vocoder_active = active;
            t2w_timings = t;
        }
        ~Signal() {
            cpu_vocoder_active = nullptr;
            t2w_timings = nullptr;
        }
    } signal(vocoder_started, &timings);
    auto& session = *impl_->context()->token2wav_session;
    if (impl_->t2w_needs_prompt) {
        // reset() alone leaves upstream's stream unstarted. Re-prime only on
        // the next waveform job, clearing acoustic/vocoder history without
        // reloading model weights or synthesizing a cancelled tail.
        impl_->bundle->start_voice_prompt(impl_->bundle->voices.front());
        impl_->t2w_needs_prompt = false;
    }
    auto& pending = impl_->pending;
    pending.insert(pending.end(), input.values.begin(), input.values.end());
    Pcm pcm;
    std::size_t start = 0;
    while (pending.size() - start >= window_size || input.final) {
        const auto remaining = pending.size() - start;
        const bool final = input.final && remaining <= window_size;
        std::vector<float> window;
        if (!session.feed_window(pending.data() + start, std::min(remaining, window_size), final, window)) {
            throw std::runtime_error("Token2Wav failed to render an acoustic window");
        }
        pcm.samples.insert(pcm.samples.end(), window.begin(), window.end());
        ++pcm.windows;
        if (final) {
            pcm.final = true;
            pending.assign(lookahead, silence_token);
            impl_->t2w_needs_prompt = impl_->streaming;
            break;
        }
        start += chunk;
    }
    if (!pcm.final) pending.erase(pending.begin(), pending.begin() + start);
    if (!std::all_of(pcm.samples.begin(), pcm.samples.end(), [](float sample) { return std::isfinite(sample); })) {
        throw std::runtime_error("Token2Wav returned non-finite PCM");
    }
    if (timings.has_mel) pcm.ms_t2w_mel = timings.mel_ms;
    if (timings.has_vocoder) pcm.ms_t2w_vocoder = timings.vocoder_ms;
    return pcm;
}

} // namespace omni::staged
