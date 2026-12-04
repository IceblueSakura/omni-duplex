// Appended to the pinned source overlay to reach private synchronous kernels.
#include "vocoder_start.hpp"

namespace omni::staged {

thread_local std::atomic_bool* cpu_vocoder_active = nullptr;

omni_context* load_native_bundle(const BundleConfig& config) {
    static std::once_flag init;
    std::call_once(init, common_init);
    auto params = std::make_unique<common_params>();
    params->model.path = config.model;
    params->apm_model = config.audio_model;
    params->vpm_model = config.vision_model;
    params->tts_model = config.tts_model;
    params->n_ctx = config.n_ctx;
    params->n_predict = max_decode_steps;
    params->n_gpu_layers = config.gpu_layers;
    params->sampling.seed = 42;
    params->cpuparams.n_threads = config.n_threads;
    auto* ctx = omni_init(params.get(), config.vision_model.empty() ? 1 : 2, /*use_tts=*/true,
                          std::filesystem::path(config.tts_model).parent_path().string(),
                          /*tts_gpu_layers=*/-1, config.vocoder_device, /*duplex_mode=*/true,
                          nullptr, nullptr, "");
    if (!ctx) return nullptr;
    params.release(); // lifetime is tied to the loaded native context
    ctx->async = false;
    ctx->sliding_window_config.mode = "off";
    // Both LLM and TTS return their owned output directly.
    delete std::exchange(ctx->tts_thread_info, nullptr);
    delete std::exchange(ctx->t2w_thread_info, nullptr);
    return ctx;
}

void free_native_bundle(omni_context* ctx) {
    std::unique_ptr<common_params> params(ctx->params);
    omni_free(ctx);
}

void clear_native_session(omni_context* ctx) {
    llama_synchronize(ctx->ctx_llama);
    llama_synchronize(ctx->ctx_tts_llama);
    audition_whisper_clear_kv_cache(ctx->ctx_audio);
    llama_memory_clear(llama_get_memory(ctx->ctx_llama), /*data=*/false);
    llama_memory_clear(llama_get_memory(ctx->ctx_tts_llama), /*data=*/false);
    common_sampler_reset(ctx->ctx_sampler);
    ctx->n_past = 0;
    ctx->n_keep = 0;
    ctx->force_listen_used = 0;
    ctx->listen_prob_scale = 1.0f;
    ctx->ended_with_listen = false;
    ctx->slide_last_was_listen = true;
    ctx->current_turn_ended = true;
    ctx->round_start_positions.clear();
    sliding_window_reset(ctx);
    ctx->sliding_window_config.mode = "off";
    ctx->tts_n_past_accumulated = 0;
    ctx->tts_all_generated_tokens.clear();
    ctx->tts_token_buffer.clear();
    ctx->tts_condition_embeddings.clear();
    ctx->tts_condition_length = 0;
    ctx->tts_condition_saved = false;
    ctx->token2wav_session->reset();
}

bool llm_prefill_text(omni_context* ctx, const char* text) {
    return eval_string(ctx, ctx->params, text, ctx->params->n_batch, &ctx->n_past, false);
}

bool llm_prefill_embeddings(omni_context* ctx, float* data, int positions) {
    return prefill_with_emb(ctx, ctx->params, data, positions, ctx->params->n_batch, &ctx->n_past);
}

bool llm_decode(omni_context* ctx, Decoded& output, bool& end_of_turn, bool force_listen) {
    return duplex_do_decode(ctx, ctx->params, "", -1, &output, &end_of_turn, force_listen);
}

bool tts_sample(omni_context* ctx, const std::vector<float>& embeddings, int count, int width,
                int part, std::vector<std::int32_t>& output, bool final) {
    return generate_audio_tokens_local(ctx, ctx->params, embeddings, count, width, part,
                                       output, final, "", /*strict=*/true);
}

} // namespace omni::staged
