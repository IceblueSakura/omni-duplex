#pragma once

#include "engine.hpp"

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

namespace omni::staged {

inline constexpr int max_decode_steps = 32;
// Distinguish policy owned by our serialized LLM stage from upstream's own
// sliding policy. The source overlay disables its implicit in-decode crop.
inline constexpr char staged_window_mode[] = "staged-turn";

// Narrow, synchronous entry points to the pinned kernels. The caller fences
// llama work before reporting completion to Runtime.
omni_context* load_native_bundle(const BundleConfig&);
void free_native_bundle(omni_context*);
void clear_native_session(omni_context*);
bool llm_prefill_text(omni_context*, const char*);
bool llm_prefill_embeddings(omni_context*, float*, int positions);
bool llm_decode(omni_context*, Decoded& output, bool& end_of_turn, bool force_listen);
bool tts_sample(omni_context*, const std::vector<float>& embeddings, int count, int width,
                int part, std::vector<std::int32_t>& output, bool final);

} // namespace omni::staged
