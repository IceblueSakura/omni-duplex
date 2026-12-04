// Included after the locked upstream omni.cpp, not compiled on its own.
#include "engine.hpp"
#include "vocoder_start.hpp"

#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace omni::staged {
namespace {

constexpr int max_decode_steps = 32;
constexpr std::size_t chunk = 25, lookahead = 3, window_size = chunk + lookahead;
constexpr std::int32_t silence_token = 4218;

struct FreeContext {
    void operator()(omni_context* context) const { omni_free(context); }
};

Encoded take_embedding(omni_context* ctx, omni_embed* embedding) {
    const std::unique_ptr<omni_embed, decltype(&omni_embed_free)> result(embedding, omni_embed_free);
    if (!result || result->n_pos <= 0) throw std::runtime_error("APM returned no audio embedding");
    const auto size = static_cast<std::size_t>(result->n_pos) * audition_n_mmproj_embd(ctx->ctx_audio);
    return {{result->embed, result->embed + size}, result->n_pos};
}

} // namespace

struct Engine::Impl {
    common_params params;
    std::unique_ptr<omni_context, FreeContext> context;
    bool streaming;
    std::uint64_t epoch = 1;
    int tts_part = 0;
    bool t2w_needs_prompt = false;
    std::string prompt_cache;
    std::vector<std::int32_t> pending = std::vector<std::int32_t>(lookahead, silence_token);
};

Engine::Engine(const EngineConfig& config) : impl_(std::make_unique<Impl>()) {
    impl_->streaming = config.streaming;
    auto& params = impl_->params;
    params.model.path = config.model;
    params.apm_model = config.audio_model;
    params.tts_model = config.tts_model;
    params.n_ctx = 4096;
    params.n_predict = max_decode_steps;
    params.n_gpu_layers = config.gpu_layers;
    params.sampling.seed = 42;
    params.cpuparams.n_threads = 4;
    common_init();
    impl_->context.reset(omni_init(&params, /*audio only=*/1, /*use_tts=*/true,
        std::filesystem::path(config.tts_model).parent_path().string(),
        /*tts_gpu_layers=*/-1, config.vocoder_device, /*duplex_mode=*/true,
        nullptr, nullptr, config.scratch));
    auto* ctx = impl_->context.get();
    if (!ctx || !ctx->ctx_tts_llama || !ctx->token2wav_initialized || ctx->use_python_token2wav) {
        throw std::runtime_error("native LLM/APM/TTS/Token2Wav initialization failed; see upstream log");
    }
    impl_->prompt_cache = (std::filesystem::path(ctx->token2wav_model_dir) / "prompt_cache.gguf").string();

    ctx->async = false; // stream_prefill(0) must not start upstream workers.
    ctx->force_listen_count = config.startup_listen;
    ctx->sliding_window_config.mode = "off"; // finite file run, not a long-session policy

    // duplex_do_decode produces at most one queue entry per outer iteration,
    // and each iteration consumes at least one of n_predict decode steps.
    auto conditions = std::make_unique<TTSThreadInfo>(max_decode_steps);
    delete std::exchange(ctx->tts_thread_info, conditions.release());
    // generate_audio_tokens_local returns the token block directly. Do not
    // allow it to submit Token2Wav work through the legacy side channel.
    delete std::exchange(ctx->t2w_thread_info, nullptr);

    if (!stream_prefill(ctx, config.voice, "", 0) || ctx->n_keep <= 0) {
        throw std::runtime_error("failed to initialize duplex system prompt");
    }
    llama_synchronize(ctx->ctx_llama);
    if (!tts_condition_graph_init(ctx)) {
        throw std::runtime_error("failed to initialize the TTS condition graph");
    }
}

Engine::~Engine() = default;

bool Engine::open_turn(std::uint64_t epoch) const {
    return impl_->streaming && impl_->epoch == epoch && impl_->tts_part != 0;
}

void Engine::enter_epoch(std::uint64_t epoch) {
    if (impl_->epoch == epoch) return;
    // Only the serialized inference worker mutates device state, after any
    // prior-epoch call has returned. LLM KV and accepted input are unaffected.
    impl_->t2w_needs_prompt = true;
    impl_->pending.assign(lookahead, silence_token);
    impl_->tts_part = 0;
    impl_->epoch = epoch;
}

Encoded Engine::encode(const std::string& wav) {
    auto* ctx = impl_->context.get();
    // The locked APM graph compute synchronizes its scheduler before the
    // embedding is read back. Copy out of upstream-owned storage.
    return take_embedding(ctx, omni_audio_embed_make_with_filename(ctx->ctx_audio, impl_->params.cpuparams.n_threads, wav));
}

Encoded Engine::encode(const std::vector<std::int16_t>& input) {
    auto* ctx = impl_->context.get();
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
    return take_embedding(ctx, omni_audio_embed_make_with_bytes(ctx->ctx_audio, impl_->params.cpuparams.n_threads, &wav));
}

Decoded Engine::decode(Encoded& input, bool last_input) {
    auto* ctx = impl_->context.get();
    auto* params = &impl_->params;
    const auto width = llama_model_n_embd(llama_get_model(ctx->ctx_llama));
    if (input.embedding.size() != static_cast<std::size_t>(input.positions) * width) {
        throw std::runtime_error("APM embedding width does not match the LLM");
    }
    const bool ok = eval_string(ctx, params, "<unit>", params->n_batch, &ctx->n_past, false)
        && prefill_with_emb(ctx, params, input.embedding.data(), input.positions, params->n_batch, &ctx->n_past)
        && duplex_do_decode(ctx, params, ctx->base_output_dir, -1);
    llama_synchronize(ctx->ctx_llama);
    if (!ok) throw std::runtime_error("duplex LLM prefill or decode failed");

    Decoded decoded;
    bool eos = false;
    auto& queue = ctx->tts_thread_info->queue;
    while (!queue.empty()) {
        std::unique_ptr<LLMOut> chunk(queue.front());
        queue.pop();
        eos = eos || chunk->is_end_of_turn;
        decoded.text += chunk->text;
        if (chunk->token_ids.empty() && chunk->hidden_states.empty()) continue;
        if (chunk->n_embd != width || chunk->hidden_states.size() != chunk->token_ids.size() * width) {
            throw std::runtime_error("LLM condition token/hidden alignment failed");
        }
        filter_special_tokens(chunk->token_ids, chunk->hidden_states, width);
        if (!chunk->token_ids.empty()) {
            decoded.conditions.push_back({std::move(chunk->token_ids), std::move(chunk->hidden_states), width});
        }
    }
    decoded.listen = ctx->ended_with_listen.load();
    const bool ongoing = impl_->streaming && impl_->tts_part != 0;
    decoded.speaks = !decoded.conditions.empty() || ongoing;
    decoded.finish_turn = decoded.speaks && (!impl_->streaming || decoded.listen || eos || last_input);
    return decoded;
}

Tokens Engine::synthesize(Decoded& input) {
    auto* ctx = impl_->context.get();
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
        const bool ok = generate_audio_tokens_local(ctx, &impl_->params, merged, count,
                                                    width, impl_->tts_part, piece, final, "", /*strict=*/true);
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

Pcm Engine::waveform(const Tokens& input, std::atomic_bool* vocoder_started) {
    struct Signal {
        explicit Signal(std::atomic_bool* active) { cpu_vocoder_active = active; }
        ~Signal() { cpu_vocoder_active = nullptr; }
    } signal(vocoder_started);
    auto& session = *impl_->context->token2wav_session;
    if (impl_->t2w_needs_prompt) {
        // reset() alone leaves upstream's stream unstarted. Re-prime only on
        // the next waveform job, clearing acoustic/vocoder history without
        // reloading model weights or synthesizing a cancelled tail.
        if (!session.t2w.start_stream_with_prompt_cache_gguf(impl_->prompt_cache, 5, 1.0f)) {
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
