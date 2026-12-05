// Injected immediately before duplex_do_decode in the generated omni overlay.
namespace {

inline llama_token sample_duplex_token_id(struct common_sampler* smpl, struct omni_context* ctx_omni) {
    float* logits = llama_get_logits_ith(ctx_omni->ctx_llama, -1);
    if (ctx_omni->duplex_mode && logits != nullptr) {
        if (ctx_omni->special_token_listen >= 0) {
            const float listen_bias = (ctx_omni->listen_prob_scale - 1.0f) * 2.0f;
            logits[ctx_omni->special_token_listen] += listen_bias;
        }
        if (ctx_omni->special_token_tts_pad >= 0) {
            logits[ctx_omni->special_token_tts_pad] = -INFINITY;
        }
        if (ctx_omni->length_penalty != 1.0f && ctx_omni->special_token_turn_eos >= 0) {
            const float eos_logit = logits[ctx_omni->special_token_turn_eos];
            logits[ctx_omni->special_token_turn_eos] =
                (eos_logit > 0) ? (eos_logit / ctx_omni->length_penalty)
                                : (eos_logit * ctx_omni->length_penalty);
        }
    }
    const llama_token id = common_sampler_sample(smpl, ctx_omni->ctx_llama, -1);
    common_sampler_accept(smpl, id, true);
    return id;
}

inline bool eval_single_token_staged(struct omni_context* ctx_omni,
                                     common_params* params,
                                     llama_token token_id,
                                     int llm_n_embd,
                                     std::vector<float>* chunk_hidden_states) {
    kv_cache_slide_window(ctx_omni, params, 1);
    llama_batch batch = llama_batch_get_one(&token_id, 1);
    llama_pos pos = ctx_omni->n_past;
    if (batch.pos == nullptr) batch.pos = &pos;
    else batch.pos[0] = pos;

    const bool want_emb = chunk_hidden_states != nullptr;
    if (want_emb) llama_set_embeddings(ctx_omni->ctx_llama, true);
    const int rc = llama_decode(ctx_omni->ctx_llama, batch);
    if (rc == 0 && want_emb) {
        if (const float* emb = llama_get_embeddings(ctx_omni->ctx_llama)) {
            chunk_hidden_states->insert(chunk_hidden_states->end(), emb, emb + llm_n_embd);
        } else {
            llama_set_embeddings(ctx_omni->ctx_llama, false);
            return false;
        }
    }
    if (want_emb) llama_set_embeddings(ctx_omni->ctx_llama, false);
    if (rc != 0) {
        LOG_ERR("%s : failed to eval token %d (n_past %d)\n", __func__, static_cast<int>(token_id), ctx_omni->n_past);
        return false;
    }
    ctx_omni->n_past += 1;
    return true;
}

enum class OmniStagedDecodeStep { Continue, Break, Error };

inline OmniStagedDecodeStep duplex_decode_staged_step(
        struct omni_context* ctx_omni,
        common_params* params,
        int llm_n_embd,
        int max_chunk_tokens,
        int& total_tokens_generated,
        int& jl,
        int& current_chunk_tokens,
        bool& llm_finish,
        bool& local_is_end_of_turn,
        bool& chunk_limit_reached,
        std::string& response,
        std::vector<llama_token>& chunk_token_ids,
        std::vector<float>& chunk_hidden_states,
        omni::staged::Decoded& output,
        std::vector<std::int32_t>* deferred_tail) {
    if (chunk_hidden_states.empty() && max_chunk_tokens > 0) {
        chunk_hidden_states.reserve(static_cast<std::size_t>(max_chunk_tokens) * llm_n_embd);
        chunk_token_ids.reserve(static_cast<std::size_t>(max_chunk_tokens));
    }
    const llama_token sampled_token = sample_duplex_token_id(ctx_omni->ctx_sampler, ctx_omni);
    total_tokens_generated++;

    const OmniTokenType token_type = get_token_type(ctx_omni, sampled_token);
    if (token_type == OmniTokenType::TURN_EOS
        || token_type == OmniTokenType::TTS_EOS
        || token_type == OmniTokenType::EOS) {
        local_is_end_of_turn = true;
        ctx_omni->current_turn_ended = true;
        print_with_timestamp("Duplex decode: turn_eos (type=%d), wait for chunk_eos\n",
                             (int) token_type);
    } else if (token_type == OmniTokenType::LISTEN) {
        if (!ctx_omni->slide_last_was_listen.load()) {
            local_is_end_of_turn = true;
            print_with_timestamp("Duplex decode: LISTEN after SPEAK, flush TTS\n");
        }
    }

    if (is_end_token(ctx_omni, sampled_token)) {
        output.sampled_tail = sampled_token;
        deferred_tail->push_back(sampled_token);
        llm_finish = true;
        if (token_type == OmniTokenType::TURN_EOS
            || token_type == OmniTokenType::TTS_EOS
            || token_type == OmniTokenType::EOS) {
            ctx_omni->current_turn_ended = true;
        }
        if (token_type == OmniTokenType::LISTEN) {
            ctx_omni->ended_with_listen = true;
            ctx_omni->slide_last_was_listen = true;
        } else {
            ctx_omni->slide_last_was_listen = false;
        }
        return OmniStagedDecodeStep::Break;
    }

    const bool text_token = is_valid_tts_token(sampled_token);
    if (!eval_single_token_staged(ctx_omni, params, sampled_token, llm_n_embd,
                                  text_token ? &chunk_hidden_states : nullptr)) {
        return OmniStagedDecodeStep::Error;
    }
    if (text_token) {
        chunk_token_ids.push_back(sampled_token);
        jl++;
        current_chunk_tokens++;
        if (max_chunk_tokens > 0 && current_chunk_tokens >= max_chunk_tokens) {
            chunk_limit_reached = true;
        }
    }

    output.kv_body.push_back({sampled_token, true, text_token});
    if (llama_vocab_is_eog(llama_model_get_vocab(llama_get_model(ctx_omni->ctx_llama)), sampled_token)) {
        response += "</s>";
    } else {
        response += common_token_to_piece(ctx_omni->ctx_llama, sampled_token);
    }
    return OmniStagedDecodeStep::Continue;
}

} // namespace
