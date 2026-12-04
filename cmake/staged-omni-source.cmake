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
file(GENERATE OUTPUT "${staged_omni_source}" CONTENT "${head}${generator}${tail}")
