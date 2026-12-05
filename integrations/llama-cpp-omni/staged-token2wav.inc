// Appended right before `namespace omni {` in the generated token2wav overlay,
// after token2wav-impl.h, ggml/gguf headers, and LOG_ERROR are defined.
#include "vocoder_start.hpp"

#include <sys/stat.h>

#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {

bool omni_t2w_fp16_enabled() {
    const char* env = std::getenv("OMNI_T2W_FP16");
    return !env || std::string_view(env) != "0";
}

bool omni_ends_with_weight(const char* name) {
    if (!name) return false;
    const std::string_view sv(name);
    constexpr std::string_view suffix = ".weight";
    return sv.size() >= suffix.size() &&
           sv.compare(sv.size() - suffix.size(), suffix.size(), suffix) == 0;
}

template <typename OffsetMap>
bool omni_load_gguf_tensors(
        const char* tag,
        gguf_context* ctx_gguf,
        ggml_context* ctx_meta,
        ggml_context* ctx_data,
        ggml_backend_t backend,
        const std::string& gguf_path,
        const OffsetMap& offsets,
        std::unordered_map<std::string, ggml_tensor*>& tensors_out,
        ggml_backend_buffer_t& buf_out,
        bool fp16_weights_only) {
    const int64_t n_tensors = gguf_get_n_tensors(ctx_gguf);
    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend);
    const bool use_fp16 = omni_t2w_fp16_enabled() && !ggml_backend_buft_is_host(buft);
    size_t n_fp16 = 0;

    tensors_out.reserve(static_cast<size_t>(n_tensors));
    std::vector<ggml_tensor*> to_load;
    to_load.reserve(static_cast<size_t>(n_tensors));
    for (int64_t i = 0; i < n_tensors; ++i) {
        const char* name = gguf_get_tensor_name(ctx_gguf, i);
        if (!name) continue;
        ggml_tensor* meta_tensor = ggml_get_tensor(ctx_meta, name);
        if (!meta_tensor) {
            LOG_ERROR("%s: missing meta tensor: %s\n", tag, name);
            return false;
        }
        const int ndims = ggml_n_dims(meta_tensor);
        const bool convert_fp16 = use_fp16 && meta_tensor->type == GGML_TYPE_F32 &&
            (fp16_weights_only ? (ndims == 2 && omni_ends_with_weight(name)) : (ndims >= 2));
        ggml_tensor* data_tensor = convert_fp16
            ? (++n_fp16, ggml_new_tensor(ctx_data, GGML_TYPE_F16, ndims, meta_tensor->ne))
            : ggml_dup_tensor(ctx_data, meta_tensor);
        if (!data_tensor) {
            LOG_ERROR("%s: failed to create tensor: %s\n", tag, name);
            return false;
        }
        ggml_set_name(data_tensor, name);
        tensors_out.emplace(std::string(name), data_tensor);
        to_load.push_back(data_tensor);
    }

    buf_out = ggml_backend_alloc_ctx_tensors_from_buft(ctx_data, buft);
    if (!buf_out) {
        LOG_ERROR("%s: backend weight alloc failed\n", tag);
        return false;
    }
    ggml_backend_buffer_set_usage(buf_out, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);

    std::ifstream fin(gguf_path, std::ios::binary);
    if (!fin) {
        LOG_ERROR("%s: failed to open file stream: %s\n", tag, gguf_path.c_str());
        return false;
    }

    const bool is_host = ggml_backend_buft_is_host(buft);
    std::vector<uint8_t> staging;
    std::vector<ggml_fp16_t> staging_f16;
    for (ggml_tensor* t : to_load) {
        const auto it = offsets.find(std::string(t->name));
        if (it == offsets.end()) {
            LOG_ERROR("%s: missing offset for tensor: %s\n", tag, t->name);
            return false;
        }
        fin.seekg(static_cast<std::streamoff>(it->second), std::ios::beg);
        if (!fin) {
            LOG_ERROR("%s: seek failed for tensor: %s\n", tag, t->name);
            return false;
        }
        ggml_tensor* meta_tensor = ggml_get_tensor(ctx_meta, t->name);
        if (t->type == GGML_TYPE_F16 && meta_tensor && meta_tensor->type == GGML_TYPE_F32) {
            const int64_t ne = ggml_nelements(t);
            const size_t src_bytes = static_cast<size_t>(ne) * sizeof(float);
            staging.resize(src_bytes);
            fin.read(reinterpret_cast<char*>(staging.data()), static_cast<std::streamsize>(src_bytes));
            if (!fin) {
                LOG_ERROR("%s: read failed for tensor: %s\n", tag, t->name);
                return false;
            }
            staging_f16.resize(static_cast<size_t>(ne));
            ggml_fp32_to_fp16_row(reinterpret_cast<const float*>(staging.data()), staging_f16.data(), ne);
            ggml_backend_tensor_set(t, staging_f16.data(), 0, ggml_nbytes(t));
        } else {
            const size_t nbytes = ggml_nbytes(t);
            if (is_host) {
                fin.read(reinterpret_cast<char*>(t->data), static_cast<std::streamsize>(nbytes));
                if (!fin) {
                    LOG_ERROR("%s: read failed for tensor: %s\n", tag, t->name);
                    return false;
                }
            } else {
                staging.resize(nbytes);
                fin.read(reinterpret_cast<char*>(staging.data()), static_cast<std::streamsize>(nbytes));
                if (!fin) {
                    LOG_ERROR("%s: read failed for tensor: %s\n", tag, t->name);
                    return false;
                }
                ggml_backend_tensor_set(t, staging.data(), 0, nbytes);
            }
        }
    }
    if (n_fp16 > 0) {
        std::fprintf(stderr, "%s: converted %zu tensors to FP16\n", tag, n_fp16);
    }
    return true;
}

template <typename FusedQkvVec, typename GetTensorFn>
bool omni_fm_build_fused_qkv(
        int depth,
        int dim,
        ggml_backend_t backend,
        ggml_context*& ctx_fused,
        ggml_backend_buffer_t& buf_fused,
        FusedQkvVec& fused_qkv,
        GetTensorFn&& get_tensor) {
    using FusedQkv = typename FusedQkvVec::value_type;
    ggml_tensor* q0 = get_tensor("estimator.blocks.0.attn.to_q.weight");
    const ggml_type w_type = (q0 && q0->type == GGML_TYPE_F16) ? GGML_TYPE_F16 : GGML_TYPE_F32;
    const size_t w_es = ggml_type_size(w_type);
    const int64_t D = static_cast<int64_t>(dim);
    const int64_t D3 = 3 * D;
    const size_t es = sizeof(float);
    const size_t w_elems = static_cast<size_t>(D * D3);
    const size_t b_elems = static_cast<size_t>(D3);

    ggml_init_params fused_params{};
    fused_params.mem_size = static_cast<size_t>(2 * depth + 1) * ggml_tensor_overhead();
    fused_params.mem_buffer = nullptr;
    fused_params.no_alloc = true;
    ctx_fused = ggml_init(fused_params);
    if (!ctx_fused) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_init(ctx_fused) failed\n");
        return false;
    }

    fused_qkv.assign(static_cast<size_t>(depth), FusedQkv{});
    for (int i = 0; i < depth; ++i) {
        ggml_tensor* w = ggml_new_tensor_2d(ctx_fused, w_type, D, D3);
        ggml_tensor* b = ggml_new_tensor_1d(ctx_fused, GGML_TYPE_F32, D3);
        if (!w || !b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_new_tensor_{1d,2d} failed at block %d\n", i);
            return false;
        }
        const std::string tag_w = "fm.fused_qkv.w." + std::to_string(i);
        const std::string tag_b = "fm.fused_qkv.b." + std::to_string(i);
        ggml_set_name(w, tag_w.c_str());
        ggml_set_name(b, tag_b.c_str());
        fused_qkv[static_cast<size_t>(i)] = FusedQkv{ w, b };
    }

    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend);
    buf_fused = ggml_backend_alloc_ctx_tensors_from_buft(ctx_fused, buft);
    if (!buf_fused) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: alloc_ctx_tensors_from_buft failed\n");
        return false;
    }
    ggml_backend_buffer_set_usage(buf_fused, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);

    std::vector<uint8_t> host_w(w_elems * w_es);
    std::vector<float> host_b(b_elems);
    const size_t seg_w_bytes = static_cast<size_t>(D * D) * w_es;
    for (int i = 0; i < depth; ++i) {
        const std::string prefix = "estimator.blocks." + std::to_string(i) + ".attn.";
        ggml_tensor* q_w = get_tensor(prefix + "to_q.weight");
        ggml_tensor* k_w = get_tensor(prefix + "to_k.weight");
        ggml_tensor* v_w = get_tensor(prefix + "to_v.weight");
        ggml_tensor* q_b = get_tensor(prefix + "to_q.bias");
        ggml_tensor* k_b = get_tensor(prefix + "to_k.bias");
        ggml_tensor* v_b = get_tensor(prefix + "to_v.bias");
        if (!q_w || !k_w || !v_w || !q_b || !k_b || !v_b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: missing src tensor at block %d\n", i);
            return false;
        }
        auto shape_ok = [D, w_type](const ggml_tensor* t, int ndim_expected) {
            if (!t || t->type != (ndim_expected == 2 ? w_type : GGML_TYPE_F32)) return false;
            if (ndim_expected == 2) {
                return t->ne[0] == D && t->ne[1] == D && t->ne[2] == 1 && t->ne[3] == 1;
            }
            return t->ne[0] == D && t->ne[1] == 1 && t->ne[2] == 1 && t->ne[3] == 1;
        };
        if (!shape_ok(q_w, 2) || !shape_ok(k_w, 2) || !shape_ok(v_w, 2) ||
            !shape_ok(q_b, 1) || !shape_ok(k_b, 1) || !shape_ok(v_b, 1)) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: shape mismatch at block %d (expected [%lld,%lld] weight / [%lld] bias)\n",
                      i, (long long) D, (long long) D, (long long) D);
            return false;
        }
        ggml_backend_tensor_get(q_w, host_w.data() + 0 * seg_w_bytes, 0, seg_w_bytes);
        ggml_backend_tensor_get(k_w, host_w.data() + 1 * seg_w_bytes, 0, seg_w_bytes);
        ggml_backend_tensor_get(v_w, host_w.data() + 2 * seg_w_bytes, 0, seg_w_bytes);
        ggml_backend_tensor_get(q_b, host_b.data() + 0 * D, 0, D * es);
        ggml_backend_tensor_get(k_b, host_b.data() + 1 * D, 0, D * es);
        ggml_backend_tensor_get(v_b, host_b.data() + 2 * D, 0, D * es);
        ggml_tensor* w = fused_qkv[static_cast<size_t>(i)].weight;
        ggml_tensor* b = fused_qkv[static_cast<size_t>(i)].bias;
        ggml_backend_tensor_set(w, host_w.data(), 0, w_elems * w_es);
        ggml_backend_tensor_set(b, host_b.data(), 0, b_elems * es);
    }
    return true;
}

struct OmniVocCpuSched {
    ggml_backend_t backend_blas = nullptr;
    ggml_backend_sched_t sched = nullptr;
    OmniVocCpuSched() = default;
    OmniVocCpuSched(ggml_backend_t blas, ggml_backend_sched_t s) : backend_blas(blas), sched(s) {}
    OmniVocCpuSched(const OmniVocCpuSched&) = delete;
    OmniVocCpuSched& operator=(const OmniVocCpuSched&) = delete;
    OmniVocCpuSched(OmniVocCpuSched&& other) noexcept
        : backend_blas(std::exchange(other.backend_blas, nullptr)), sched(std::exchange(other.sched, nullptr)) {}
    OmniVocCpuSched& operator=(OmniVocCpuSched&& other) noexcept {
        if (this != &other) {
            free();
            backend_blas = std::exchange(other.backend_blas, nullptr);
            sched = std::exchange(other.sched, nullptr);
        }
        return *this;
    }
    ~OmniVocCpuSched() { free(); }
    void free() {
        if (sched) { ggml_backend_sched_free(sched); sched = nullptr; }
        if (backend_blas) { ggml_backend_free(backend_blas); backend_blas = nullptr; }
    }
};

std::mutex g_voc_sched_mtx;
std::unordered_map<const omni::vocoder::voc_hg2_model*, OmniVocCpuSched> g_voc_scheds;

int omni_voc_cpu_threads(int requested) {
    if (const char* env = std::getenv("OMNI_VOC_THREADS")) {
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && *end == '\0' && parsed > 0 && parsed <= 64) {
            return static_cast<int>(parsed);
        }
    }
    return requested > 0 ? requested : 1;
}

bool omni_voc_blas_enabled() {
    const char* env = std::getenv("OMNI_VOC_BLAS");
    return !env || std::string_view(env) != "0";
}

void omni_voc_init_sched(const omni::vocoder::voc_hg2_model* self,
                         ggml_backend_t backend,
                         int cpu_threads) {
    if (!self || !backend || !ggml_backend_is_cpu(backend) || !omni_voc_blas_enabled()) {
        return;
    }
    ggml_backend_t blas = ggml_backend_init_by_type(GGML_BACKEND_DEVICE_TYPE_ACCEL, nullptr);
    if (!blas) return;
    ggml_backend_t backends[2] = { blas, backend };
    ggml_backend_buffer_type_t bufts[2] = { ggml_backend_cpu_buffer_type(), ggml_backend_cpu_buffer_type() };
    ggml_backend_sched_t sched = ggml_backend_sched_new(backends, bufts, 2, GGML_DEFAULT_GRAPH_SIZE * 4, false, false);
    if (sched) {
        OmniVocCpuSched entry(blas, sched);
        {
            std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
            std::swap(g_voc_scheds[self], entry);
        }
        std::fprintf(stderr, "voc_hg2_model: CPU+BLAS(AMX) sched enabled (cpu_threads=%d)\n", cpu_threads);
    } else {
        ggml_backend_free(blas);
    }
}

void omni_voc_free_sched(const omni::vocoder::voc_hg2_model* self) {
    OmniVocCpuSched removed;
    {
        std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
        auto it = g_voc_scheds.find(self);
        if (it != g_voc_scheds.end()) {
            removed = std::move(it->second);
            g_voc_scheds.erase(it);
        }
    }
}

bool omni_voc_alloc_graph(const omni::vocoder::voc_hg2_model* model,
                          ggml_cgraph* gf,
                          bool& use_sched,
                          ggml_backend_sched_t& voc_sched) {
    voc_sched = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
        auto it = g_voc_scheds.find(model);
        if (it != g_voc_scheds.end()) voc_sched = it->second.sched;
    }
    const int n_nodes = ggml_graph_n_nodes(gf);
    use_sched = voc_sched && (n_nodes > 0) && (n_nodes * 2 <= GGML_DEFAULT_GRAPH_SIZE * 4);
    if (!use_sched) {
        if (!ggml_gallocr_alloc_graph(model->galloc, gf)) {
            LOG_ERROR("voc_hg2_runner_eval_stream: ggml_gallocr_alloc_graph failed\n");
            return false;
        }
        return true;
    }
    ggml_backend_sched_reset(voc_sched);
    auto assign_unalloc_leaf = [&](ggml_tensor* t) {
        while (t && t->view_src) t = t->view_src;
        if (t && t->op == GGML_OP_NONE && t->buffer == nullptr) {
            ggml_backend_sched_set_tensor_backend(voc_sched, t, model->backend);
        }
    };
    for (int i = 0; i < n_nodes; ++i) {
        ggml_tensor* node = ggml_graph_node(gf, i);
        if (!node) continue;
        assign_unalloc_leaf(node->view_src);
        for (int j = 0; j < GGML_MAX_SRC; ++j) {
            assign_unalloc_leaf(node->src[j]);
        }
    }
    if (!ggml_backend_sched_alloc_graph(voc_sched, gf)) {
        LOG_ERROR("voc_hg2_runner_eval_stream: ggml_backend_sched_alloc_graph failed\n");
        return false;
    }
    return true;
}

ggml_status omni_voc_compute_graph(const omni::vocoder::voc_hg2_model* model,
                                   ggml_cgraph* gf,
                                   bool use_sched,
                                   ggml_backend_sched_t voc_sched) {
    auto* active = omni::staged::cpu_vocoder_active;
    if (active && !ggml_backend_is_cpu(model->backend)) active = nullptr;
    if (active) {
        active->store(true, std::memory_order_release);
        if (auto* wake = omni::staged::cpu_vocoder_wake) wake(omni::staged::cpu_vocoder_wake_ctx);
    }
    const ggml_status st = use_sched ? ggml_backend_sched_graph_compute(voc_sched, gf)
                                     : ggml_backend_graph_compute(model->backend, gf);
    if (active) active->store(false, std::memory_order_release);
    return st;
}

void omni_t2w_record_timings(double mel_ms, double voc_ms, bool ran_vocoder) {
    auto* timings = omni::staged::t2w_timings;
    if (!timings) return;
    timings->mel_ms += mel_ms;
    timings->has_mel = true;
    if (ran_vocoder) {
        timings->vocoder_ms += voc_ms;
        timings->has_vocoder = true;
    }
}

struct OmniCachedPromptCache {
    std::string path;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    omni::flow::flowStreamCacheHost cache_host;
    std::vector<float> spk_bc;
    int64_t B = 0;
    int n_timesteps = 0;
    float temperature = 1.0f;
};

constexpr size_t kT2mPromptCacheCapacity = 4;
std::mutex g_t2m_prompt_cache_mtx;
std::unordered_map<const omni::flow::Token2Mel*, std::list<std::shared_ptr<const OmniCachedPromptCache>>> g_t2m_prompt_caches;

bool omni_prompt_file_stamp(const std::string& path, uint64_t& size_out, int64_t& mtime_ns_out) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return false;
    size_out = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
    mtime_ns_out = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL + st.st_mtimespec.tv_nsec;
#else
    mtime_ns_out = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
#endif
    return true;
}

void omni_erase_t2m_prompt_cache(const omni::flow::Token2Mel* self) {
    std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
    g_t2m_prompt_caches.erase(self);
}

template <typename LoaderFn>
std::shared_ptr<const OmniCachedPromptCache> omni_t2m_get_or_load_prompt_cache(
        const omni::flow::Token2Mel* self,
        const std::string& path,
        LoaderFn&& loader) {
    uint64_t file_size = 0;
    int64_t mtime_ns = 0;
    const bool stamped = omni_prompt_file_stamp(path, file_size, mtime_ns);
    if (stamped) {
        std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
        auto map_it = g_t2m_prompt_caches.find(self);
        if (map_it != g_t2m_prompt_caches.end()) {
            auto& lru = map_it->second;
            for (auto it = lru.begin(); it != lru.end(); ++it) {
                if ((*it)->path == path && (*it)->size == file_size && (*it)->mtime_ns == mtime_ns) {
                    lru.splice(lru.begin(), lru, it);
                    return *it;
                }
            }
        }
    }
    auto loaded = std::make_shared<OmniCachedPromptCache>();
    if (!loader(path, loaded->cache_host, loaded->spk_bc, loaded->B, loaded->n_timesteps, loaded->temperature)) {
        LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: failed to load cache gguf: %s\n", path.c_str());
        return nullptr;
    }
    if (loaded->B != 1) {
        LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: only B=1 is supported (got %lld)\n",
                  (long long) loaded->B);
        return nullptr;
    }
    if (!stamped) omni_prompt_file_stamp(path, file_size, mtime_ns);
    loaded->path = path;
    loaded->size = file_size;
    loaded->mtime_ns = mtime_ns;
    {
        std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
        auto& lru = g_t2m_prompt_caches[self];
        for (auto it = lru.begin(); it != lru.end();) {
            if ((*it)->path == path) it = lru.erase(it);
            else ++it;
        }
        lru.push_front(loaded);
        while (lru.size() > kT2mPromptCacheCapacity) lru.pop_back();
    }
    return loaded;
}

} // namespace
