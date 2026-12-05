// Appended to the pinned source overlay to reach private synchronous kernels.
#include "vocoder_start.hpp"

#include <stdexcept>
#include <string_view>

bool omni_image_embed_make_chunks_with_bytes(vision_ctx* ctx, int n_threads, const std::uint8_t* bytes,
                                             std::size_t size, std::vector<std::vector<float>>& chunks) {
    const std::unique_ptr<vision_image_u8, decltype(&vision_image_u8_free)> image(
        vision_image_u8_init(), vision_image_u8_free);
    return vision_image_load_from_bytes(bytes, size, image.get()) &&
           encode_image_with_vision_chunks(ctx, n_threads, image.get(), chunks);
}

omni_context* omni_init(common_params* params, int media_type, bool use_tts, std::string tts_bin_dir,
                        int tts_gpu_layers, const std::string& token2wav_device, bool duplex_mode,
                        llama_model* existing_model, llama_context* existing_ctx, const std::string& base_output_dir) {
    return omni_init_staged(params, media_type, use_tts, std::move(tts_bin_dir), tts_gpu_layers,
                            token2wav_device, duplex_mode, existing_model, existing_ctx, base_output_dir, {});
}

namespace omni::staged {

void BundleProgress::report(Stage stage, bool vision) const noexcept {
    if (!callback) return;
    constexpr const char* stages[]{"validating", "llm", "tts", "apm", "vpm", "token2wav", "warming_up"};
    const auto index = static_cast<int>(stage);
    const int skipped = !vision && stage > Stage::Vpm ? 1 : 0;
    const float progress = static_cast<float>(index - skipped) / (vision ? 7 : 6);
    // The callback is an observer, not part of initialization or its error path.
    try { callback(stages[index], progress, user_data); }
    catch (...) {} // never propagate a C++ callback exception through the C ABI
}

thread_local std::atomic_bool* cpu_vocoder_active = nullptr;
thread_local Token2WavTimings* t2w_timings = nullptr;

namespace {
void configure_vision(omni_context* ctx, vision_ctx* vision) {
    if (!vision) throw std::runtime_error("native VPM initialization failed; see upstream log");
    if (vision_n_mmproj_embd(vision) != llama_model_n_embd(llama_get_model(ctx->ctx_llama))) {
        throw std::runtime_error("VPM projection width does not match the LLM");
    }
    vision_set_max_slice_nums(vision, 1); // one overview, no tiled slices
}

void require_vision_model(const std::string& path) {
    if (!std::filesystem::is_regular_file(path)) {
        throw std::runtime_error("VPM model file not found: " + path);
    }
}

void apply_llm_temperature(omni_context* ctx, float temp) {
    if (ctx->params->sampling.temp == temp) {
        common_sampler_reset(ctx->ctx_sampler);
        return;
    }
    ctx->params->sampling.temp = temp;
    common_sampler* replacement = common_sampler_init(ctx->model, ctx->params->sampling);
    if (!replacement) throw std::runtime_error("failed to reinitialize LLM sampler");
    common_sampler_free(ctx->ctx_sampler);
    ctx->ctx_sampler = replacement;
}
} // namespace

omni_context* load_native_bundle(const BundleConfig& config, const BundleProgress& progress) {
    if (config.enable_vision) require_vision_model(config.vision_model);
    static std::once_flag init;
    std::call_once(init, common_init);
    auto params = std::make_unique<common_params>();
    params->model.path = config.model;
    params->apm_model = config.audio_model;
    if (config.enable_vision) params->vpm_model = config.vision_model;
    params->tts_model = config.tts_model;
    params->n_ctx = config.n_ctx;
    params->n_predict = max_decode_steps;
    params->n_gpu_layers = config.gpu_layers;
    params->sampling.seed = 42;
    params->cpuparams.n_threads = config.n_threads;
    auto* ctx = omni_init_staged(params.get(), config.enable_vision ? 2 : 1, /*use_tts=*/true,
                                 std::filesystem::path(config.tts_model).parent_path().string(),
                                 /*tts_gpu_layers=*/-1, config.vocoder_device, /*duplex_mode=*/true,
                                 nullptr, nullptr, "", progress);
    if (!ctx) return nullptr;
    params.release(); // lifetime is tied to the loaded native context
    ctx->async = false;
    ctx->sliding_window_config.mode = "off";
    // Both LLM and TTS return their owned output directly.
    delete std::exchange(ctx->tts_thread_info, nullptr);
    delete std::exchange(ctx->t2w_thread_info, nullptr);
    std::unique_ptr<omni_context, decltype(&free_native_bundle)> guard(ctx, free_native_bundle);
    if (config.enable_vision) configure_vision(ctx, ctx->ctx_vision);
    return guard.release();
}

void free_native_bundle(omni_context* ctx) {
    std::unique_ptr<common_params> params(ctx->params);
    omni_free(ctx);
}

void load_native_vision(omni_context* ctx, const std::string& model_path) {
    require_vision_model(model_path);
    std::unique_ptr<vision_ctx, decltype(&vision_free)> vision(
        vision_init(model_path.c_str(), vision_context_params{true, GGML_LOG_LEVEL_INFO, nullptr}), vision_free);
    configure_vision(ctx, vision.get());
    ctx->ctx_vision = vision.release();
}

void unload_native_vision(omni_context* ctx) noexcept {
    vision_free(ctx->ctx_vision);
    ctx->ctx_vision = nullptr;
}

void clear_native_session(omni_context* ctx) {
    llama_synchronize(ctx->ctx_llama);
    llama_synchronize(ctx->ctx_tts_llama);
    audition_whisper_clear_kv_cache(ctx->ctx_audio);
    llama_memory_clear(llama_get_memory(ctx->ctx_llama), /*data=*/false);
    llama_memory_clear(llama_get_memory(ctx->ctx_tts_llama), /*data=*/false);
    ctx->force_listen_used = 0;
    ctx->force_listen_count = 3;
    ctx->listen_prob_scale = 1.0f;
    ctx->max_new_speak_tokens_per_chunk = 26;
    ctx->tts_temperature = 0.8f;
    apply_llm_temperature(ctx, 0.8f);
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
}

void configure_native_session(omni_context* ctx, const SessionConfig& config) {
    ctx->force_listen_count = config.startup_listen;
    ctx->listen_prob_scale = config.listen_prob_scale;
    ctx->max_new_speak_tokens_per_chunk = config.max_new_speak_tokens_per_chunk;
    ctx->tts_temperature = config.tts_temperature;
    apply_llm_temperature(ctx, config.llm_temperature);
}

void load_token_emb_cache(omni_context* ctx, TokenEmbCache& out) {
    out = {};
    const llama_model* model = llama_get_model(ctx->ctx_llama);
    const int hidden = llama_model_n_embd(model);

    auto load_text = [&](const char* text, std::vector<float>& dst, int& n_pos) {
        std::vector<llama_token> toks = common_tokenize(ctx->ctx_llama, text, false, true);
        if (toks.empty()) throw std::runtime_error("duplex prefill marker tokenized to an empty sequence");
        // Retain the count even if the embedding lookup fails and prefill uses tokens.
        n_pos = static_cast<int>(toks.size());
        dst.resize(toks.size() * static_cast<std::size_t>(hidden));
        if (llama_model_token_embd(model, toks.data(), n_pos, dst.data()) != 0) dst.clear();
    };

    out.width = hidden;
    load_text("<unit>", out.unit_emb, out.unit_pos);
    load_text("<unit><image>", out.unit_image_emb, out.unit_image_pos);
    load_text("</image>", out.image_end_emb, out.image_end_pos);
    load_text("<slice>", out.slice_start_emb, out.slice_start_pos);
    load_text("</slice>", out.slice_end_emb, out.slice_end_pos);
    load_text("\n", out.newline_emb, out.newline_pos);

    const llama_token special_ids[] = {
        ctx->special_token_listen,
        ctx->special_token_unit_end,
        ctx->special_token_chunk_eos,
        ctx->special_token_chunk_tts_eos,
        ctx->special_token_turn_eos,
        ctx->special_token_tts_eos,
        ctx->special_token_eos,
    };
    for (llama_token id : special_ids) {
        if (id >= 0 && out.token_embs.find(id) == out.token_embs.end()) {
            std::vector<float> row(static_cast<std::size_t>(hidden));
            if (llama_model_token_embd(model, &id, 1, row.data()) == 0) {
                out.token_embs.emplace(static_cast<std::int32_t>(id), std::move(row));
            }
        }
    }

}

void llm_tokenize_literal(omni_context* ctx, const std::string& text, std::vector<std::int32_t>& out) {
    auto tokens = common_tokenize(ctx->ctx_llama, text, /*add_special=*/false, /*parse_special=*/false);
    const auto* vocab = llama_model_get_vocab(llama_get_model(ctx->ctx_llama));
    for (const auto tok : tokens) {
        // The pinned tokenizer still matches USER_DEFINED tokens with
        // parse_special=false. Fail closed if a GGUF labels a marker that way.
        const std::string_view piece = llama_vocab_get_text(vocab, tok);
        if (llama_vocab_is_control(vocab, tok) || llama_vocab_is_eog(vocab, tok) ||
            piece == "<unit>" || piece == "</unit>" || piece == "<|listen|>" || piece == "<|im_end|>" ||
            piece == "<image>" || piece == "</image>" || piece == "<slice>" || piece == "</slice>") {
            throw std::invalid_argument("literal user text tokenized to a duplex control token");
        }
    }
    out = std::move(tokens);
}

bool llm_prefill_text(omni_context* ctx, const char* text) {
    return eval_string(ctx, ctx->params, text, ctx->params->n_batch, &ctx->n_past, false);
}

bool llm_prefill_tokens(omni_context* ctx, const std::vector<std::int32_t>& tokens) {
    if (tokens.empty()) return true;
    std::vector<llama_token> tmp(tokens.begin(), tokens.end());
    return eval_tokens(ctx, ctx->params, tmp, ctx->params->n_batch, &ctx->n_past);
}

bool llm_prefill_embeddings(omni_context* ctx, float* data, int positions) {
    return prefill_with_emb(ctx, ctx->params, data, positions, ctx->params->n_batch, &ctx->n_past);
}

bool llm_decode(omni_context* ctx, Decoded& output, bool& end_of_turn, bool force_listen,
                std::vector<std::int32_t>& deferred_tail) {
    return duplex_do_decode(ctx, ctx->params, "", -1, &output, &end_of_turn, force_listen, &deferred_tail);
}

bool tts_sample(omni_context* ctx, const std::vector<float>& embeddings, int count, int width,
                int part, std::vector<std::int32_t>& output, bool final) {
    return generate_audio_tokens_local(ctx, ctx->params, embeddings, count, width, part,
                                       output, final, "", /*strict=*/true);
}

} // namespace omni::staged
