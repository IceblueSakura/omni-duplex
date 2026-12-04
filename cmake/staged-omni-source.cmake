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

omni_replace_required(decoder "const std::string & debug_dir, int round_idx)"
    "const std::string & debug_dir, int round_idx, omni::staged::Decoded* output = nullptr, bool* end_of_turn = nullptr, bool force_listen = false)")
# Write the actual Listen transition to KV, not a post-inference override.
omni_replace_required(decoder "if (ctx_omni->force_listen_used < ctx_omni->force_listen_count) {\n        ctx_omni->force_listen_used++;" [=[const bool startup_listen = ctx_omni->force_listen_used < ctx_omni->force_listen_count;
    if (force_listen || startup_listen) {
        if (startup_listen) ctx_omni->force_listen_used++;]=])
omni_replace_required(decoder "eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past);"
    "if (!eval_tokens(ctx_omni, params, tokens, params->n_batch, &ctx_omni->n_past) && output) return false;")
omni_replace_required(decoder "&& !chunk_limit_reached)" "&& !chunk_limit_reached\n               && (!output || il + total_tokens_generated < max_tgt_len))")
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
    "#include \"staged-kernels.hpp\"\n#include <filesystem>\n#include <utility>\n${head}${generator}${before_decode}${decoder}${after_decode}\n#include \"staged-kernels.inc\"\n")
