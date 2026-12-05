#pragma once

#include "engine.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct omni_context;
struct omni_embed;
struct audition_ctx;
struct audition_audio_u8;
struct vision_ctx;

// Symbols implemented by the pinned upstream source but not declared in omni.h.
bool audition_read_binary_file(const char*, std::vector<std::uint8_t>*);
omni_embed* omni_audio_embed_make_with_bytes(audition_ctx*, int, audition_audio_u8*);
bool omni_image_embed_make_chunks_with_filename(vision_ctx*, int, std::string,
                                                std::vector<std::vector<float>>&);
bool omni_image_embed_make_chunks_with_bytes(vision_ctx*, int, const std::uint8_t*, std::size_t,
                                             std::vector<std::vector<float>>&);

namespace omni::staged {

inline constexpr int max_decode_steps = 32;
// Distinguish policy owned by our serialized LLM stage from upstream's own
// sliding policy. The source overlay disables its implicit in-decode crop.
inline constexpr char staged_window_mode[] = "staged-turn";

struct ApmKvSnapshot {
    int iter = 0;
    int ref_tokens = 0;
    int n_layer = 0;
    int n_state = 0;
    int cache_size = 0;
    std::size_t elem_bytes = 0;
    std::vector<std::uint8_t> k_bytes;
    std::vector<std::uint8_t> v_bytes;
};

struct TokenEmbCache {
    int width = 0;
    std::vector<float> unit_emb;
    std::vector<float> unit_image_emb;
    std::vector<float> image_end_emb;
    std::vector<float> slice_start_emb;
    std::vector<float> slice_end_emb;
    std::vector<float> newline_emb;
    int unit_pos = 0;
    int unit_image_pos = 0;
    int image_end_pos = 0;
    int slice_start_pos = 0;
    int slice_end_pos = 0;
    int newline_pos = 0;
    std::unordered_map<std::int32_t, std::vector<float>> token_embs;

    bool valid() const {
        return width > 0 && !unit_emb.empty() && !unit_image_emb.empty() && !image_end_emb.empty() &&
               !slice_start_emb.empty() && !slice_end_emb.empty() && !newline_emb.empty();
    }
};

// Narrow, synchronous entry points to the pinned kernels. The caller fences
// llama work before reporting completion to Runtime.
omni_context* load_native_bundle(const BundleConfig&, const BundleProgress&);
void free_native_bundle(omni_context*);
void load_native_vision(omni_context*, const std::string& model_path);
void unload_native_vision(omni_context*) noexcept;
void clear_native_session(omni_context*);
void configure_native_session(omni_context*, const SessionConfig&);
bool apm_save_kv_snapshot(audition_ctx*, int ref_tokens, ApmKvSnapshot& out);
bool apm_restore_kv_snapshot(audition_ctx*, const ApmKvSnapshot& snap);
void load_token_emb_cache(omni_context*, TokenEmbCache& out);
bool apm_encode_pcm16(omni_context*, int n_threads, const std::int16_t* pcm, std::size_t frames, Encoded& out);
void llm_tokenize_literal(omni_context*, const std::string& text, std::vector<std::int32_t>& out);
bool llm_prefill_text(omni_context*, const char*);
bool llm_prefill_tokens(omni_context*, const std::vector<std::int32_t>& tokens);
bool llm_prefill_embeddings(omni_context*, float*, int positions);
bool llm_decode(omni_context*, Decoded& output, bool& end_of_turn, bool force_listen,
                std::vector<std::int32_t>& deferred_tail);
bool tts_sample(omni_context*, const std::vector<float>& embeddings, int count, int width,
                int part, std::vector<std::int32_t>& output, bool final);

} // namespace omni::staged
