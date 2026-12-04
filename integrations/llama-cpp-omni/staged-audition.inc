#include "staged-kernels.hpp"

#include <algorithm>
#include <cstring>

namespace omni::staged {

bool apm_save_kv_snapshot(audition_ctx* ctx, int ref_tokens, ApmKvSnapshot& out) {
    out = {};
    if (!ctx) return false;
    const auto& kv = ctx->whisper_kv_cache;
    if (!kv.buffer || kv.n_layer <= 0 || kv.size <= 0 ||
        static_cast<int>(kv.k_l.size()) != kv.n_layer ||
        static_cast<int>(kv.v_l.size()) != kv.n_layer) {
        return false;
    }
    if (ref_tokens <= 0 || ref_tokens > kv.size) return false;

    const auto elem_bytes = ggml_element_size(kv.k_l[0]);
    if (elem_bytes == 0 || ggml_element_size(kv.v_l[0]) != elem_bytes ||
        kv.k_l[0]->ne[0] % kv.size != 0) {
        return false;
    }
    const int n_state = static_cast<int>(kv.k_l[0]->ne[0] / kv.size);
    if (n_state <= 0 || ggml_nbytes(kv.v_l[0]) != static_cast<std::size_t>(n_state) * kv.size * elem_bytes) {
        return false;
    }

    const std::size_t k_layer_bytes = static_cast<std::size_t>(ref_tokens) * n_state * elem_bytes;
    const std::size_t v_row_full = static_cast<std::size_t>(kv.size) * elem_bytes;
    const std::size_t v_row_keep = static_cast<std::size_t>(ref_tokens) * elem_bytes;

    out.iter = kv.iter;
    out.ref_tokens = ref_tokens;
    out.n_layer = kv.n_layer;
    out.n_state = n_state;
    out.cache_size = kv.size;
    out.elem_bytes = elem_bytes;
    out.k_bytes.resize(static_cast<std::size_t>(kv.n_layer) * k_layer_bytes);
    out.v_bytes.resize(static_cast<std::size_t>(kv.n_layer) * n_state * v_row_keep);

    std::vector<std::uint8_t> v_scratch(static_cast<std::size_t>(n_state) * v_row_full);
    for (int il = 0; il < kv.n_layer; ++il) {
        std::uint8_t* k_dst = out.k_bytes.data() + static_cast<std::size_t>(il) * k_layer_bytes;
        ggml_backend_tensor_get(kv.k_l[il], k_dst, 0, k_layer_bytes);

        ggml_backend_tensor_get(kv.v_l[il], v_scratch.data(), 0, v_scratch.size());
        std::uint8_t* v_dst = out.v_bytes.data() + static_cast<std::size_t>(il) * n_state * v_row_keep;
        for (int row = 0; row < n_state; ++row) {
            std::memcpy(v_dst + static_cast<std::size_t>(row) * v_row_keep,
                        v_scratch.data() + static_cast<std::size_t>(row) * v_row_full,
                        v_row_keep);
        }
    }
    return true;
}

bool apm_restore_kv_snapshot(audition_ctx* ctx, const ApmKvSnapshot& snap) {
    if (!ctx || snap.ref_tokens <= 0 || snap.n_layer <= 0 || snap.n_state <= 0 || snap.cache_size <= 0) {
        return false;
    }
    auto& kv = ctx->whisper_kv_cache;
    if (!kv.buffer || kv.n_layer != snap.n_layer || kv.size != snap.cache_size ||
        static_cast<int>(kv.k_l.size()) != kv.n_layer ||
        static_cast<int>(kv.v_l.size()) != kv.n_layer) {
        return false;
    }
    const auto elem_bytes = ggml_element_size(kv.k_l[0]);
    if (elem_bytes != snap.elem_bytes ||
        kv.k_l[0]->ne[0] != static_cast<std::int64_t>(snap.n_state) * kv.size ||
        ggml_nbytes(kv.v_l[0]) != static_cast<std::size_t>(snap.n_state) * kv.size * elem_bytes) {
        return false;
    }

    const std::size_t k_layer_bytes = static_cast<std::size_t>(snap.ref_tokens) * snap.n_state * elem_bytes;
    const std::size_t v_row_full = static_cast<std::size_t>(kv.size) * elem_bytes;
    const std::size_t v_row_keep = static_cast<std::size_t>(snap.ref_tokens) * elem_bytes;
    if (snap.k_bytes.size() != static_cast<std::size_t>(kv.n_layer) * k_layer_bytes ||
        snap.v_bytes.size() != static_cast<std::size_t>(kv.n_layer) * snap.n_state * v_row_keep) {
        return false;
    }

    ggml_backend_buffer_clear(kv.buffer, 0);
    std::vector<std::uint8_t> v_scratch(static_cast<std::size_t>(snap.n_state) * v_row_full, 0);
    for (int il = 0; il < kv.n_layer; ++il) {
        const std::uint8_t* k_src = snap.k_bytes.data() + static_cast<std::size_t>(il) * k_layer_bytes;
        ggml_backend_tensor_set(kv.k_l[il], k_src, 0, k_layer_bytes);

        const std::uint8_t* v_src = snap.v_bytes.data() + static_cast<std::size_t>(il) * snap.n_state * v_row_keep;
        for (int row = 0; row < snap.n_state; ++row) {
            std::memcpy(v_scratch.data() + static_cast<std::size_t>(row) * v_row_full,
                        v_src + static_cast<std::size_t>(row) * v_row_keep,
                        v_row_keep);
        }
        ggml_backend_tensor_set(kv.v_l[il], v_scratch.data(), 0, v_scratch.size());
    }
    kv.iter = snap.iter;
    return true;
}

} // namespace omni::staged
