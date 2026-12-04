# The pinned TTS helper's bool means "some tokens", not "inference succeeded".
# In particular, it conflates an immediate EOS with a sampling error and also
# hides a sampling error after a partial sequence. Keep that interface for
# upstream callers and expose an opt-in strict result to our staged adapter.
function(omni_replace_required var before after)
    string(FIND "${${var}}" "${before}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "Pinned staged upstream seam changed: ${before}")
    endif()
    string(REPLACE "${before}" "${after}" replaced "${${var}}")
    set(${var} "${replaced}" PARENT_SCOPE)
endfunction()

set(omni_source "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/omni.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${omni_source}")
file(READ "${omni_source}" original)
string(FIND "${original}" "static bool generate_audio_tokens_local(" begin)
string(FIND "${original}" "// Helper function to play WAV file" end)
if(begin LESS 0 OR end LESS begin)
    message(FATAL_ERROR "Pinned staged TTS generator not found")
endif()
math(EXPR length "${end} - ${begin}")
string(SUBSTRING "${original}" 0 ${begin} head)
string(SUBSTRING "${original}" ${begin} ${length} generator)
string(SUBSTRING "${original}" ${end} -1 tail)

omni_replace_required(head "static void kv_cache_slide_window(struct omni_context* ctx_omni, common_params* params, int chunk_size) {"
    "static void kv_cache_slide_window(struct omni_context* ctx_omni, common_params* params, int chunk_size) {\n    if (ctx_omni->sliding_window_config.mode == omni::staged::staged_window_mode) return;")
omni_replace_required(head "const bool turn_mode = (cfg.mode == \"turn\");"
    "const bool turn_mode = (cfg.mode == \"turn\" || cfg.mode == omni::staged::staged_window_mode);")

# TTS sampling & head_code matvec optimizations.
omni_replace_required(head [=[    std::sort(sorted_probs.begin(), sorted_probs.end(), 
              [](const auto& a, const auto& b) { return a.first > b.first; });
    
    // 3. Collect tokens within top_p and top_k, but keep at least min_tokens_to_keep
    std::vector<float> filtered_probs;
    std::vector<int> filtered_indices;
    float cum_prob = 0.0f;
    
    for (const auto& p : sorted_probs) {]=] [=[    const int keep_k = std::min(num_tokens, std::max(top_k > 0 ? top_k : num_tokens, min_tokens_to_keep));
    std::partial_sort(sorted_probs.begin(), sorted_probs.begin() + keep_k, sorted_probs.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });

    // 3. Collect tokens within top_p and top_k, but keep at least min_tokens_to_keep
    std::vector<float> filtered_probs;
    std::vector<int> filtered_indices;
    float cum_prob = 0.0f;

    for (int idx_sorted = 0; idx_sorted < keep_k; ++idx_sorted) {
        const auto& p = sorted_probs[idx_sorted];]=])

omni_replace_required(head
    "if (is_first_token_overall && ctx_omni->tts_condition_saved && ctx_omni->tts_condition_length > 0) {"
    "if (!ctx_omni->duplex_mode && is_first_token_overall && ctx_omni->tts_condition_saved && ctx_omni->tts_condition_length > 0) {")

omni_replace_required(head [=[    for (int i = 0; i < num_audio_tokens; ++i) {
        const float * row = head_code_w + i * hidden_size;
        float sum = 0.0f;
        for (int j = 0; j < hidden_size; ++j) {
            sum += hidden_state[j] * row[j];
        }
        audio_logits[i] = sum;
    }]=] [=[#ifdef __APPLE__
    cblas_sgemv(CblasRowMajor, CblasNoTrans,
                num_audio_tokens, hidden_size,
                1.0f, head_code_w, hidden_size,
                hidden_state, 1,
                0.0f, audio_logits.data(), 1);
#else
    for (int i = 0; i < num_audio_tokens; ++i) {
        const float * row = head_code_w + i * hidden_size;
        float sum = 0.0f;
        for (int j = 0; j < hidden_size; ++j) {
            sum += hidden_state[j] * row[j];
        }
        audio_logits[i] = sum;
    }
#endif]=])

omni_replace_required(head
    "if (ctx_omni->duplex_mode && is_eos && !is_final_text_chunk) {"
    "if (ctx_omni->duplex_mode && is_eos) {")

omni_replace_required(generator "const std::string& output_dir = \"\"" "const std::string& output_dir = \"\", bool strict = false")
omni_replace_required(generator "bool first_chunk_pushed = false;" "bool first_chunk_pushed = false;\n    bool sampled_eos = false, sampling_failed = false;")
omni_replace_required(generator "if (sampled_token_abs == 0) {" "if (sampled_token_abs == 0) {\n            sampling_failed = true;")
omni_replace_required(generator "if (relative_idx < 0 || relative_idx >= num_audio_tokens) {" "if (relative_idx < 0 || relative_idx >= num_audio_tokens) {\n            sampling_failed = true;")
omni_replace_required(generator "bool is_eos = (relative_idx == num_audio_tokens - 1);" "bool is_eos = (relative_idx == num_audio_tokens - 1);\n        sampled_eos = is_eos;")
omni_replace_required(generator "return !output_audio_tokens.empty();" "return strict ? !sampling_failed && (sampled_eos || !output_audio_tokens.empty()) : !output_audio_tokens.empty();")

set(staged_omni_source "${CMAKE_CURRENT_BINARY_DIR}/omni_private_overlay.cpp")
# eval_id_with_hidden allocates with malloc, including for sampled stop tokens.
# Own the returned block before filtering or taking any loop exit.
set(sample_hidden "ctx_omni->n_past, hidden_states, sampled_token);\n\n            total_tokens_generated++;")
omni_replace_required(tail "${sample_hidden}"
    "ctx_omni->n_past, hidden_states, sampled_token);\n            std::unique_ptr<float, decltype(&std::free)> hidden_owner(hidden_states, std::free);\n\n            total_tokens_generated++;")

# Let the staged caller take ownership at generation, before any legacy queue.
# Isolate the substitutions to the locked synchronous duplex decoder.
string(FIND "${tail}" "static bool duplex_do_decode(" begin)
string(FIND "${tail}" "// llm thread 主循环" end)
if(begin LESS 0 OR end LESS begin)
    message(FATAL_ERROR "Pinned staged duplex decoder not found")
endif()
math(EXPR length "${end} - ${begin}")
string(SUBSTRING "${tail}" 0 ${begin} before_decode)
string(SUBSTRING "${tail}" ${begin} ${length} decoder)
string(SUBSTRING "${tail}" ${end} -1 after_decode)

omni_replace_required(decoder "static bool duplex_do_decode(" [=[static void sample_duplex_token_only(struct common_sampler * smpl, struct omni_context * ctx_omni,
                                     llama_token & token_id, std::string & piece) {
    float * logits = llama_get_logits_ith(ctx_omni->ctx_llama, -1);
    if (ctx_omni->duplex_mode && logits != nullptr) {
        if (ctx_omni->special_token_listen >= 0) {
            float listen_bias = (ctx_omni->listen_prob_scale - 1.0f) * 2.0f;
            logits[ctx_omni->special_token_listen] += listen_bias;
        }
        if (ctx_omni->special_token_tts_pad >= 0) {
            logits[ctx_omni->special_token_tts_pad] = -INFINITY;
        }
        if (ctx_omni->length_penalty != 1.0f && ctx_omni->special_token_turn_eos >= 0) {
            float eos_logit = logits[ctx_omni->special_token_turn_eos];
            if (eos_logit > 0) {
                logits[ctx_omni->special_token_turn_eos] = eos_logit / ctx_omni->length_penalty;
            } else {
                logits[ctx_omni->special_token_turn_eos] = eos_logit * ctx_omni->length_penalty;
            }
        }
    }
    const llama_token id = common_sampler_sample(smpl, ctx_omni->ctx_llama, -1);
    token_id = id;
    common_sampler_accept(smpl, id, true);
    if (llama_vocab_is_eog(llama_model_get_vocab(llama_get_model(ctx_omni->ctx_llama)), id)) {
        piece = "</s>";
    } else {
        piece = common_token_to_piece(ctx_omni->ctx_llama, id);
    }
}

static bool duplex_do_decode(]=])

omni_replace_required(decoder "const std::string & debug_dir, int round_idx)"
    "const std::string & debug_dir, int round_idx, omni::staged::Decoded* output = nullptr, bool* end_of_turn = nullptr, bool force_listen = false, std::vector<std::int32_t>* deferred_tail = nullptr)")
# Write the actual Listen transition to KV, or defer tail tokens until next unit's fused prefill.
omni_replace_required(decoder [=[    if (ctx_omni->force_listen_used < ctx_omni->force_listen_count) {
        ctx_omni->force_listen_used++;
        if (ctx_omni->special_token_listen >= 0) {
            common_sampler_accept(ctx_omni->ctx_sampler, ctx_omni->special_token_listen, true);
            std::vector<llama_token> tokens = {ctx_omni->special_token_listen};
            eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past);
        }
        if (ctx_omni->special_token_unit_end >= 0) {
            std::vector<llama_token> tokens = {ctx_omni->special_token_unit_end};
            eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past);
        }]=] [=[    const bool startup_listen = ctx_omni->force_listen_used < ctx_omni->force_listen_count;
    if (force_listen || startup_listen) {
        if (startup_listen) ctx_omni->force_listen_used++;
        if (ctx_omni->special_token_listen >= 0) {
            common_sampler_accept(ctx_omni->ctx_sampler, ctx_omni->special_token_listen, true);
        }
        if (output && deferred_tail) {
            if (ctx_omni->special_token_listen >= 0) {
                deferred_tail->push_back(ctx_omni->special_token_listen);
            }
            if (ctx_omni->special_token_unit_end >= 0) {
                deferred_tail->push_back(ctx_omni->special_token_unit_end);
            }
        } else {
            if (ctx_omni->special_token_listen >= 0) {
                std::vector<llama_token> tokens = {ctx_omni->special_token_listen};
                if (!eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past) && output) return false;
            }
            if (ctx_omni->special_token_unit_end >= 0) {
                std::vector<llama_token> tokens = {ctx_omni->special_token_unit_end};
                if (!eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past) && output) return false;
            }
        }]=])
omni_replace_required(decoder [=[        while (jl < step_size && !llm_finish
               && !ctx_omni->break_event.load()
               && !chunk_limit_reached)
        {]=] [=[        while (jl < step_size && !llm_finish
               && !ctx_omni->break_event.load()
               && !chunk_limit_reached
               && (!output || il + total_tokens_generated < max_tgt_len))
        {
            if (output && deferred_tail) {
                llama_token sampled_token = 0;
                std::string sampled_piece;
                sample_duplex_token_only(ctx_omni->ctx_sampler, ctx_omni, sampled_token, sampled_piece);
                total_tokens_generated++;

                OmniTokenType token_type = get_token_type(ctx_omni, sampled_token);
                if (token_type == OmniTokenType::TURN_EOS
                    || token_type == OmniTokenType::TTS_EOS
                    || token_type == OmniTokenType::EOS) {
                    local_is_end_of_turn           = true;
                    ctx_omni->current_turn_ended   = true;
                    print_with_timestamp("Duplex decode: turn_eos (type=%d), wait for chunk_eos\n",
                                         (int)token_type);
                } else if (token_type == OmniTokenType::LISTEN) {
                    if (!ctx_omni->slide_last_was_listen.load()) {
                        local_is_end_of_turn = true;
                        print_with_timestamp("Duplex decode: LISTEN after SPEAK, flush TTS\n");
                    }
                }

                if (is_end_token(ctx_omni, sampled_token)) {
                    deferred_tail->push_back(sampled_token);
                    llm_finish = true;
                    if (token_type == OmniTokenType::TURN_EOS
                        || token_type == OmniTokenType::TTS_EOS
                        || token_type == OmniTokenType::EOS) {
                        ctx_omni->current_turn_ended = true;
                    }
                    if (token_type == OmniTokenType::LISTEN) {
                        ctx_omni->ended_with_listen     = true;
                        ctx_omni->slide_last_was_listen = true;
                    } else {
                        ctx_omni->slide_last_was_listen = false;
                    }
                    break;
                }

                if (is_valid_tts_token(sampled_token)) {
                    float * hidden_states = nullptr;
                    if (!eval_id_with_hidden(ctx_omni, params, sampled_token, &ctx_omni->n_past, hidden_states) ||
                        hidden_states == nullptr) {
                        std::free(hidden_states);
                        return false;
                    }
                    std::unique_ptr<float, decltype(&std::free)> hidden_owner(hidden_states, std::free);
                    chunk_token_ids.push_back(sampled_token);
                    chunk_hidden_states.insert(chunk_hidden_states.end(),
                                               hidden_states, hidden_states + llm_n_embd);
                    jl++;
                    current_chunk_tokens++;
                    if (max_chunk_tokens > 0 && current_chunk_tokens >= max_chunk_tokens) {
                        chunk_limit_reached = true;
                    }
                } else {
                    if (!eval_id(ctx_omni, params, sampled_token, &ctx_omni->n_past)) {
                        return false;
                    }
                }

                response += sampled_piece;
                continue;
            }]=])

omni_replace_required(decoder [=[        // chunk 限制：强制补 <|chunk_eos|> token 结束本轮
        if (chunk_limit_reached) {
            if (ctx_omni->special_token_chunk_eos >= 0) {
                std::vector<llama_token> t = {ctx_omni->special_token_chunk_eos};
                eval_tokens(ctx_omni, params, t, params->n_batch, &ctx_omni->n_past);
            }
            llm_finish            = true;
            current_chunk_tokens  = 0;
        }

        // duplex chunk 末尾写入 </unit>
        if (ctx_omni->special_token_unit_end >= 0) {
            std::vector<llama_token> t = {ctx_omni->special_token_unit_end};
            eval_tokens(ctx_omni, params, t, params->n_batch, &ctx_omni->n_past);
        }]=] [=[        const bool will_exit_loop =
            llm_finish || chunk_limit_reached ||
            (il + total_tokens_generated >= max_tgt_len) ||
            ctx_omni->break_event.load();

        // chunk 限制：强制补 <|chunk_eos|> token 结束本轮
        if (chunk_limit_reached) {
            if (ctx_omni->special_token_chunk_eos >= 0) {
                if (output && deferred_tail) {
                    deferred_tail->push_back(ctx_omni->special_token_chunk_eos);
                } else {
                    std::vector<llama_token> t = {ctx_omni->special_token_chunk_eos};
                    if (!eval_tokens(ctx_omni, params, t, params->n_batch, &ctx_omni->n_past) && output) return false;
                }
            }
            llm_finish            = true;
            current_chunk_tokens  = 0;
        }

        // duplex chunk 末尾写入 </unit>（仅在确定退出循环时延迟到下一轮 fused prefill）
        if (ctx_omni->special_token_unit_end >= 0) {
            if (output && deferred_tail && will_exit_loop) {
                deferred_tail->push_back(ctx_omni->special_token_unit_end);
            } else {
                std::vector<llama_token> t = {ctx_omni->special_token_unit_end};
                if (!eval_tokens(ctx_omni, params, t, params->n_batch, &ctx_omni->n_past) && output) return false;
            }
        }]=])
omni_replace_required(decoder "if (ctx_omni->sliding_window_config.mode != \"off\") {"
    "if (!output && ctx_omni->sliding_window_config.mode != \"off\") {")
omni_replace_required(decoder "if (ctx_omni->ended_with_listen) {\n        ctx_omni->round_start_positions"
    "if ((!output || ctx_omni->sliding_window_config.mode != omni::staged::staged_window_mode) && ctx_omni->ended_with_listen) {\n        ctx_omni->round_start_positions")
omni_replace_required(decoder "if (!response.empty()) {" "if (!output && !response.empty()) {")
omni_replace_required(decoder "if (ctx_omni->use_tts && ctx_omni->tts_thread_info" [=[if (output && (!response.empty() || llm_finish)) {
            *end_of_turn = *end_of_turn || local_is_end_of_turn;
            output->text += response;
            if (chunk_hidden_states.size() != chunk_token_ids.size() * llm_n_embd) return false;
            filter_special_tokens(chunk_token_ids, chunk_hidden_states, llm_n_embd);
            if (!chunk_token_ids.empty()) {
                output->conditions.push_back({std::move(chunk_token_ids), std::move(chunk_hidden_states), llm_n_embd});
            }
        } else if (!output && ctx_omni->use_tts && ctx_omni->tts_thread_info]=])
set(text_lock "std::lock_guard<std::mutex> tl(ctx_omni->text_mtx);")
omni_replace_required(decoder "{\n            ${text_lock}\n            ctx_omni->text_queue.push_back(\"__IS_LISTEN__\");"
    "if (!output) {\n            ${text_lock}\n            ctx_omni->text_queue.push_back(\"__IS_LISTEN__\");")
omni_replace_required(decoder "{\n                        ${text_lock}\n                        ctx_omni->text_queue.push_back(\"__IS_LISTEN__\");"
    "if (!output) {\n                        ${text_lock}\n                        ctx_omni->text_queue.push_back(\"__IS_LISTEN__\");")
omni_replace_required(decoder "{\n        ${text_lock}\n        if (!ctx_omni->ended_with_listen)"
    "if (!output) {\n        ${text_lock}\n        if (!ctx_omni->ended_with_listen)")
omni_replace_required(decoder "{\n        std::lock_guard<std::mutex> lock(ctx_omni->text_mtx);"
    "if (!output) {\n        std::lock_guard<std::mutex> lock(ctx_omni->text_mtx);")

file(GENERATE OUTPUT "${staged_omni_source}" CONTENT
    "#ifdef __APPLE__\n#define ACCELERATE_NEW_LAPACK\n#include <Accelerate/Accelerate.h>\n#endif\n#include \"staged-kernels.hpp\"\n#include <filesystem>\n#include <utility>\n${head}${generator}${before_decode}${decoder}${after_decode}\n#include \"staged-kernels.inc\"\n")
