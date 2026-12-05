#ifdef __APPLE__
#define ACCELERATE_NEW_LAPACK
#include <Accelerate/Accelerate.h>
#endif

#include <algorithm>
#include <utility>
#include <vector>

namespace {

inline int omni_tts_partial_sort_probs(
        std::vector<std::pair<float, int>>& sorted_probs,
        int top_k,
        int min_tokens_to_keep) {
    const int num_tokens = static_cast<int>(sorted_probs.size());
    const int keep_k = std::min(num_tokens, std::max(top_k > 0 ? top_k : num_tokens, min_tokens_to_keep));
    std::partial_sort(sorted_probs.begin(), sorted_probs.begin() + keep_k, sorted_probs.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });
    return keep_k;
}

inline void omni_tts_head_code_matvec(
        const float* head_code_w,
        const float* hidden_state,
        float* audio_logits,
        int num_audio_tokens,
        int hidden_size) {
#ifdef __APPLE__
    cblas_sgemv(CblasRowMajor, CblasNoTrans,
                num_audio_tokens, hidden_size,
                1.0f, head_code_w, hidden_size,
                hidden_state, 1,
                0.0f, audio_logits, 1);
#else
    for (int i = 0; i < num_audio_tokens; ++i) {
        const float* row = head_code_w + i * hidden_size;
        float sum = 0.0f;
        for (int j = 0; j < hidden_size; ++j) {
            sum += hidden_state[j] * row[j];
        }
        audio_logits[i] = sum;
    }
#endif
}

} // namespace
