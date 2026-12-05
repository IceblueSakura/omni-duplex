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

# Retain omni_init's public entry point (wrapped in staged-kernels.inc) and
# report only phases reached in the pinned loader's actual control flow.
omni_replace_required(head [=[struct omni_context * omni_init(struct common_params * params, int media_type, bool use_tts, std::string tts_bin_dir,
                                int tts_gpu_layers, const std::string & token2wav_device, bool duplex_mode,
                                llama_model * existing_model, llama_context * existing_ctx,
                                const std::string & base_output_dir) {]=] [=[static omni_context * omni_init_staged(common_params * params, int media_type, bool use_tts, std::string tts_bin_dir,
                                int tts_gpu_layers, const std::string & token2wav_device, bool duplex_mode,
                                llama_model * existing_model, llama_context * existing_ctx,
                                const std::string & base_output_dir, const omni::staged::BundleProgress& progress) {
    using LoadStage = omni::staged::BundleProgress::Stage;
    const bool has_vision = media_type == 2;]=])
omni_replace_required(head "        model = llama_init(params, params->model.path);"
    "        progress.report(LoadStage::Llm, has_vision);\n        model = llama_init(params, params->model.path);")
omni_replace_required(head "        llama_model * tts_model = llama_init_tts(params, params->tts_model, tts_gpu_layers);"
    "        progress.report(LoadStage::Tts, has_vision);\n        llama_model * tts_model = llama_init_tts(params, params->tts_model, tts_gpu_layers);")
omni_replace_required(head "    ctx_omni->ctx_audio = audition_init(params->apm_model.c_str(),"
    "    progress.report(LoadStage::Apm, has_vision);\n    ctx_omni->ctx_audio = audition_init(params->apm_model.c_str(),")
omni_replace_required(head "        auto * ctx_vision = vision_init(vision_path,"
    "        progress.report(LoadStage::Vpm, has_vision);\n        auto * ctx_vision = vision_init(vision_path,")
omni_replace_required(head "        if (all_files_exist && !skip_cpp_token2wav) {"
    "        if (all_files_exist && !skip_cpp_token2wav) {\n            progress.report(LoadStage::Token2Wav, has_vision);")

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
    
    for (const auto& p : sorted_probs) {]=] [=[    const int keep_k = omni_tts_partial_sort_probs(sorted_probs, top_k, min_tokens_to_keep);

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
    }]=]
    "    omni_tts_head_code_matvec(head_code_w, hidden_state, audio_logits.data(), num_audio_tokens, hidden_size);")

omni_replace_required(head
    "if (ctx_omni->duplex_mode && is_eos && !is_final_text_chunk) {"
    "if (ctx_omni->duplex_mode && is_eos) {")

omni_replace_required(head [=[    float temperature = 0.8f;       // TTSSamplingParams.temperature = 0.8
    float top_p = 0.85f;            // TTSSamplingParams.top_p = 0.85
    int top_k = 25;                 // TTSSamplingParams.top_k = 25
    float repetition_penalty = 1.05f; // TTSSamplingParams.repetition_penalty = 1.05
    int win_size = 16;              // TTSSamplingParams.win_size = 16
    float tau_r = 0.1f;             // TTSSamplingParams.tau_r = 0.1
    int min_tokens_to_keep = 3;     // Python: TopPLogitsWarper/TopKLogitsWarper default
    
    // Get temperature from params if specified (for argmax mode)
    bool use_argmax = (params->sampling.temp <= 0.0f);
    
    int selected_relative_idx;
    if (use_argmax) {]=] [=[    float temperature = ctx_omni->tts_temperature;
    float top_p = 0.85f;            // TTSSamplingParams.top_p = 0.85
    int top_k = 25;                 // TTSSamplingParams.top_k = 25
    float repetition_penalty = 1.05f; // TTSSamplingParams.repetition_penalty = 1.05
    int win_size = 16;              // TTSSamplingParams.win_size = 16
    float tau_r = 0.1f;             // TTSSamplingParams.tau_r = 0.1
    int min_tokens_to_keep = 3;     // Python: TopPLogitsWarper/TopKLogitsWarper default
    
    if (ctx_omni->duplex_mode && force_no_eos) {
        int eos_relative_idx = num_audio_tokens - 1;  // EOS token relative index: 6561
        audio_logits[eos_relative_idx] = -std::numeric_limits<float>::infinity();
    }
    bool use_argmax = (temperature <= 0.0f);
    
    int selected_relative_idx;
    if (use_argmax) {]=])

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

omni_replace_required(decoder "static bool duplex_do_decode(" "#include \"staged-omni-decode.inc\"\n\nstatic bool duplex_do_decode(")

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
                output->sampled_tail = ctx_omni->special_token_listen;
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
                const auto step = duplex_decode_staged_step(
                    ctx_omni, params, llm_n_embd, max_chunk_tokens,
                    total_tokens_generated, jl, current_chunk_tokens,
                    llm_finish, local_is_end_of_turn, chunk_limit_reached,
                    response, chunk_token_ids, chunk_hidden_states, *output, deferred_tail);
                if (step == OmniStagedDecodeStep::Continue) continue;
                if (step == OmniStagedDecodeStep::Break) break;
                return false;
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
                if (output) output->kv_body.push_back({ctx_omni->special_token_unit_end, false, false});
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
    "#include \"staged-omni-tts.inc\"\n#include \"staged-kernels.hpp\"\n#include <filesystem>\n#include <utility>\n${head}${generator}${before_decode}${decoder}${after_decode}\n#include \"staged-kernels.inc\"\n")
