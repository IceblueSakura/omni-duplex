#include "engine.hpp"
#include "staged-kernels.hpp"
#include "vocoder_start.hpp"

#include "omni.h"
#include "audition.h"
#include "vision.h"
#include "token2wav/token2wav.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace omni::staged {
namespace {

constexpr std::size_t chunk = 25, lookahead = 3, window_size = chunk + lookahead;
constexpr std::int32_t silence_token = 4218;
// At most one </unit> per decoder iteration, plus termination and media tags.
constexpr int unit_control_reserve = 2 * max_decode_steps + 8;

struct FreeContext {
    void operator()(omni_context* context) const { free_native_bundle(context); }
};

Encoded take_embedding(omni_context* ctx, omni_embed* embedding) {
    const std::unique_ptr<omni_embed, decltype(&omni_embed_free)> result(embedding, omni_embed_free);
    if (!result || result->n_pos <= 0) throw std::runtime_error("APM returned no audio embedding");
    const auto size = static_cast<std::size_t>(result->n_pos) * audition_n_mmproj_embd(ctx->ctx_audio);
    return {{result->embed, result->embed + size}, result->n_pos, {}};
}

} // namespace

struct ModelBundle::Impl {
    std::unique_ptr<omni_context, FreeContext> context;
    std::string prompt_cache;
    std::unique_ptr<audition_audio_f32, decltype(&audition_audio_f32_free)> voice{nullptr, audition_audio_f32_free};
    int threads;
    std::atomic_bool leased{false};
    bool t2w_needs_prompt = false;
};

ModelBundle::ModelBundle(const BundleConfig& config) : impl_(std::make_shared<Impl>()) {
    if (config.n_ctx <= 0 || config.n_threads <= 0) {
        throw std::invalid_argument("n_ctx and n_threads must be positive");
    }
    impl_->threads = config.n_threads;
    impl_->context.reset(load_native_bundle(config));
    auto* ctx = impl_->context.get();
    if (!ctx || !ctx->ctx_tts_llama || !ctx->token2wav_initialized || ctx->use_python_token2wav) {
        throw std::runtime_error("native LLM/APM/TTS/Token2Wav initialization failed; see upstream log");
    }
    if (ctx->special_token_listen < 0 || ctx->special_token_unit_end < 0) {
        throw std::runtime_error("LLM is missing required duplex Listen or unit-end token");
    }
    impl_->prompt_cache = (std::filesystem::path(ctx->token2wav_model_dir) / "prompt_cache.gguf").string();
    if (!config.vision_model.empty()) {
        if (!ctx->ctx_vision) throw std::runtime_error("native VPM initialization failed");
        if (vision_n_mmproj_embd(ctx->ctx_vision) != llama_model_n_embd(llama_get_model(ctx->ctx_llama)))
            throw std::runtime_error("VPM projection width does not match the LLM");
        vision_set_max_slice_nums(ctx->ctx_vision, 1); // one overview, no tiled high-resolution slices
    }

    if (audition_n_mmproj_embd(ctx->ctx_audio) != llama_model_n_embd(llama_get_model(ctx->ctx_llama))) {
        throw std::runtime_error("APM projection width does not match the LLM");
    }
    audition_audio_u8 wav;
    audition_audio_f32* mel = nullptr;
    const bool ok = audition_read_binary_file(config.voice.c_str(), &wav.buf) &&
        audition_audio_preprocess(ctx->ctx_audio, &wav, &mel);
    impl_->voice.reset(mel);
    if (!ok) throw std::runtime_error("failed to preprocess the reference voice");
    if (!tts_condition_graph_init(ctx)) {
        throw std::runtime_error("failed to initialize the TTS condition graph");
    }
}

ModelBundle::~ModelBundle() = default;

struct DuplexSession::Impl {
    std::shared_ptr<ModelBundle::Impl> bundle;
    bool streaming;
    std::uint64_t epoch = 1;
    int tts_part = 0;
    bool t2w_needs_prompt;
    std::vector<std::int32_t> pending = std::vector<std::int32_t>(lookahead, silence_token);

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
};

DuplexSession::DuplexSession(ModelBundle& bundle, const SessionConfig& config) {
    if (config.startup_listen < 0 || config.system_prompt.find('\0') != std::string::npos) {
        throw std::invalid_argument("invalid startup_listen or system_prompt");
    }
    impl_ = std::make_unique<Impl>(bundle.impl_, config.streaming);
    auto* ctx = impl_->context();
    ctx->force_listen_count = config.startup_listen;
    if (config.sliding_window) {
        if (!llama_memory_can_shift(llama_get_memory(ctx->ctx_llama))) {
            throw std::invalid_argument("the LLM memory does not support KV position shifts");
        }
        ctx->sliding_window_config.mode = staged_window_mode;
    }
    const auto system = "<|im_start|>system\n" + config.system_prompt + "\n<|audio_start|>";
    // Reference audio also seeds the streaming APM. Restore that state by
    // encoding cached mel from empty KV, not by reusing just the LLM embedding.
    auto* voice = bundle.impl_->voice.get();
    const auto positions = audition_n_output_tokens(ctx->ctx_audio, voice);
    if (positions <= 0) throw std::runtime_error("reference voice produced no APM positions");
    const auto width = audition_n_mmproj_embd(ctx->ctx_audio);
    std::vector<float> embedding(static_cast<std::size_t>(positions) * width);
    if (!audition_audio_encode(ctx->ctx_audio, bundle.impl_->threads, voice, embedding.data())) {
        throw std::runtime_error("failed to encode the reference voice");
    }
    if (!llm_prefill_text(ctx, system.c_str()) ||
        !llm_prefill_embeddings(ctx, embedding.data(), positions) ||
        !llm_prefill_text(ctx, "<|audio_end|><|im_end|>\n")) {
        throw std::runtime_error("failed to prefill duplex system prompt and voice");
    }
    // Preserve the same system/user boundary as the pinned duplex template.
    ctx->n_keep = ctx->n_past;
    if (!llm_prefill_text(ctx, "<|im_start|>user\n")) {
        throw std::runtime_error("failed to prefill duplex user prefix");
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
    // prior-epoch call has returned. LLM KV and accepted input are unaffected.
    impl_->t2w_needs_prompt = true;
    impl_->pending.assign(lookahead, silence_token);
    impl_->tts_part = 0;
    impl_->epoch = epoch;
}

Encoded DuplexSession::encode(const FileUnit& input) {
    auto* ctx = impl_->context();
    // The locked APM graph compute synchronizes its scheduler before the
    // embedding is read back. Copy out of upstream-owned storage.
    const auto threads = impl_->bundle->threads;
    auto encoded = take_embedding(ctx, omni_audio_embed_make_with_filename(ctx->ctx_audio, threads, input.wav));
    if (!input.image.empty()) {
        if (!ctx->ctx_vision) throw std::invalid_argument("image input requires a loaded VPM");
        std::vector<std::vector<float>> chunks;
        if (!omni_image_embed_make_chunks_with_filename(ctx->ctx_vision, threads, input.image, chunks) ||
            chunks.size() != 1 || chunks.front().empty())
            throw std::runtime_error("VPM failed to encode image overview: " + input.image);
        encoded.overview = std::move(chunks.front());
    }
    return encoded;
}

Encoded DuplexSession::encode(const std::vector<std::int16_t>& input) {
    auto* ctx = impl_->context();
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
    return take_embedding(ctx, omni_audio_embed_make_with_bytes(ctx->ctx_audio, impl_->bundle->threads, &wav));
}

void DuplexSession::set_listen_prob_scale(float scale) {
    if (!(scale >= 0 && scale <= max_listen_prob_scale)) throw std::invalid_argument("invalid listen_prob_scale");
    impl_->context()->listen_prob_scale = scale;
}

Decoded DuplexSession::decode(Encoded& input, bool last_input, UnitFlags flags) {
    auto* ctx = impl_->context();
    const auto width = llama_model_n_embd(llama_get_model(ctx->ctx_llama));
    if (input.positions <= 0 || input.embedding.size() != static_cast<std::size_t>(input.positions) * width) {
        throw std::runtime_error("APM embedding width does not match the LLM");
    }
    const auto visual_positions = input.overview.size() / width;
    if (input.overview.size() % width != 0) throw std::runtime_error("VPM embedding width does not match the LLM");
    const bool sliding = ctx->sliding_window_config.mode == staged_window_mode;
    if (sliding) {
        const std::size_t needed = unit_control_reserve + static_cast<std::size_t>(input.positions) + visual_positions;
        const auto free = static_cast<std::int64_t>(llama_n_ctx_seq(ctx->ctx_llama)) - ctx->n_past;
        if (free < 0 || needed > static_cast<std::size_t>(free)) {
            throw std::runtime_error("unit exceeds the reserved LLM KV space");
        }
        sliding_window_register_unit_start(ctx);
    }
    const auto text = [&](const char* s) { return llm_prefill_text(ctx, s); };
    bool prefix_ok;
    if (input.overview.empty()) {
        prefix_ok = text("<unit>");
    } else {
        prefix_ok = text("<unit><image>") && llm_prefill_embeddings(ctx, input.overview.data(),
            static_cast<int>(visual_positions)) && text("</image>");
    }
    Decoded decoded;
    bool eos = false;
    const bool ok = prefix_ok
        && llm_prefill_embeddings(ctx, input.embedding.data(), input.positions)
        && llm_decode(ctx, decoded, eos, flags.force_listen);
    llama_synchronize(ctx->ctx_llama);
    if (!ok) throw std::runtime_error("duplex LLM prefill or decode failed");

    decoded.listen = ctx->ended_with_listen.load();
    const bool ongoing = impl_->streaming && impl_->tts_part != 0;
    decoded.speaks = !decoded.conditions.empty() || ongoing;
    decoded.finish_turn = decoded.speaks && (!impl_->streaming || decoded.listen || eos || last_input);
    if (sliding) {
        sliding_window_register_unit_end(ctx, input.overview.empty() ? "audio" : "omni", {}, decoded.listen);
        if (decoded.finish_turn) ++ctx->current_turn_id;
    }
    return decoded;
}

std::optional<KvTelemetry> DuplexSession::maintain_kv() {
    auto* ctx = impl_->context();
    const auto& window = ctx->sliding_window_config;
    if (window.mode != staged_window_mode) return std::nullopt;
    if (ctx->n_past > window.high_water_tokens &&
        (!sliding_window_enforce(ctx) || ctx->n_past > window.low_water_tokens)) {
        throw std::runtime_error("LLM KV slide did not reach its low watermark");
    }
    return kv_status();
}

std::optional<KvTelemetry> DuplexSession::kv_status() const {
    auto* ctx = impl_->context();
    if (ctx->sliding_window_config.mode != staged_window_mode) return std::nullopt;
    const auto memory = llama_get_memory(ctx->ctx_llama);
    const auto used = llama_memory_seq_pos_max(memory, 0) + 1;
    int accounted = ctx->system_preserve_length;
    for (const auto& unit : ctx->unit_history) accounted += unit.length;
    if (used != ctx->n_past || used != accounted || llama_memory_seq_pos_min(memory, 0) != 0) {
        throw std::runtime_error("LLM KV positions no longer agree with the preserved prefix and unit ledger");
    }
    return KvTelemetry{used, static_cast<int>(llama_n_ctx_seq(ctx->ctx_llama)), ctx->system_preserve_length,
                       ctx->total_dropped_turns, ctx->total_dropped_units};
}

Tokens DuplexSession::synthesize(Decoded& input) {
    auto* ctx = impl_->context();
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
    return tokens;
}

Pcm DuplexSession::waveform(const Tokens& input, std::atomic_bool* vocoder_started) {
    struct Signal {
        explicit Signal(std::atomic_bool* active) { cpu_vocoder_active = active; }
        ~Signal() { cpu_vocoder_active = nullptr; }
    } signal(vocoder_started);
    auto& session = *impl_->context()->token2wav_session;
    if (impl_->t2w_needs_prompt) {
        // reset() alone leaves upstream's stream unstarted. Re-prime only on
        // the next waveform job, clearing acoustic/vocoder history without
        // reloading model weights or synthesizing a cancelled tail.
        if (!session.t2w.start_stream_with_prompt_cache_gguf(impl_->bundle->prompt_cache, 5, 1.0f)) {
            throw std::runtime_error("Token2Wav could not restart from the voice prompt cache");
        }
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
    return pcm;
}

} // namespace omni::staged
