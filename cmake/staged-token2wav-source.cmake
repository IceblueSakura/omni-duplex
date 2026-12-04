set(t2w_relative "token2wav/token2wav-impl.cpp")
set(t2w_source "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/${t2w_relative}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${t2w_source}")
file(READ "${t2w_source}" t2w)

set(voc_compute "omni::flow::profile::ScopeTimer _t(\"voc.compute\");\n        const ggml_status st = ggml_backend_graph_compute(model->backend, gf);")
omni_replace_required(t2w "${voc_compute}" [=[omni::flow::profile::ScopeTimer _t("voc.compute");
        auto* active = omni::staged::cpu_vocoder_active;
        if (active && !ggml_backend_is_cpu(model->backend)) active = nullptr;
        if (active) active->store(true, std::memory_order_relaxed);
        const ggml_status st = use_sched ? ggml_backend_sched_graph_compute(voc_sched, gf)
                                         : ggml_backend_graph_compute(model->backend, gf);
        if (active) active->store(false, std::memory_order_relaxed);]=])

# CPU HiFi-GAN AMX/BLAS scheduler + P-core thread tuning.
set(voc_init_head "bool voc_hg2_model::voc_hg2_model_init_from_gguf(")
omni_replace_required(t2w "${voc_init_head}" [=[struct OmniVocCpuSched {
    ggml_backend_t backend_blas = nullptr;
    ggml_backend_sched_t sched = nullptr;
    void free() {
        if (sched) { ggml_backend_sched_free(sched); sched = nullptr; }
        if (backend_blas) { ggml_backend_free(backend_blas); backend_blas = nullptr; }
    }
};
static std::mutex g_voc_sched_mtx;
static std::unordered_map<const omni::vocoder::voc_hg2_model*, OmniVocCpuSched> g_voc_scheds;

static int omni_voc_cpu_threads(int requested) {
    if (const char* env = std::getenv("OMNI_VOC_THREADS")) {
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && *end == '\0' && parsed > 0 && parsed <= 64) {
            return static_cast<int>(parsed);
        }
    }
    return requested > 0 ? requested : 1;
}

static bool omni_voc_blas_enabled() {
    const char* env = std::getenv("OMNI_VOC_BLAS");
    return !env || std::string_view(env) != "0";
}

static ggml_backend_sched_t omni_voc_get_sched(const omni::vocoder::voc_hg2_model* model) {
    std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
    auto it = g_voc_scheds.find(model);
    return it == g_voc_scheds.end() ? nullptr : it->second.sched;
}

bool voc_hg2_model::voc_hg2_model_init_from_gguf(]=])

set(voc_cpu_threads [=[    if (!hg_backend_is_device(backend) && num_threads > 1) {
        ggml_backend_cpu_set_n_threads(backend, num_threads);
        std::fprintf(stderr, "voc_hg2_model: CPU backend using %d threads\n", num_threads);
    }]=])
omni_replace_required(t2w "${voc_cpu_threads}" [=[    const int cpu_threads = !hg_backend_is_device(backend) ? omni_voc_cpu_threads(num_threads) : num_threads;
    if (!hg_backend_is_device(backend) && cpu_threads > 1) {
        ggml_backend_cpu_set_n_threads(backend, cpu_threads);
        std::fprintf(stderr, "voc_hg2_model: CPU backend using %d threads\n", cpu_threads);
    }]=])

set(voc_galloc_init [=[    if (!galloc) {
        LOG_ERROR( "voc_hg2_model_init_from_gguf: failed to create gallocr\n");
        voc_hg2_model_free();
        return false;
    }

    // 释放模型资源
    return true;]=])
omni_replace_required(t2w "${voc_galloc_init}" [=[    if (!galloc) {
        LOG_ERROR( "voc_hg2_model_init_from_gguf: failed to create gallocr\n");
        voc_hg2_model_free();
        return false;
    }
    if (!hg_backend_is_device(backend) && omni_voc_blas_enabled()) {
        ggml_backend_t blas = ggml_backend_init_by_type(GGML_BACKEND_DEVICE_TYPE_ACCEL, nullptr);
        if (blas) {
            ggml_backend_t backends[2] = { blas, backend };
            ggml_backend_buffer_type_t bufts[2] = { ggml_backend_cpu_buffer_type(), ggml_backend_cpu_buffer_type() };
            ggml_backend_sched_t sched = ggml_backend_sched_new(backends, bufts, 2, GGML_DEFAULT_GRAPH_SIZE * 4, false, false);
            if (sched) {
                std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
                g_voc_scheds[this] = OmniVocCpuSched{ blas, sched };
                std::fprintf(stderr, "voc_hg2_model: CPU+BLAS(AMX) sched enabled (cpu_threads=%d)\n", cpu_threads);
            } else {
                ggml_backend_free(blas);
            }
        }
    }

    // 释放模型资源
    return true;]=])

set(voc_free_body [=[void voc_hg2_model::voc_hg2_model_free() {
    weights_owner.reset();]=])
omni_replace_required(t2w "${voc_free_body}" [=[void voc_hg2_model::voc_hg2_model_free() {
    {
        std::lock_guard<std::mutex> lock(g_voc_sched_mtx);
        auto it = g_voc_scheds.find(this);
        if (it != g_voc_scheds.end()) {
            it->second.free();
            g_voc_scheds.erase(it);
        }
    }
    weights_owner.reset();]=])

set(voc_alloc_block [=[    ggml_cgraph * gf = ggml_new_graph_custom(ctx, GGML_DEFAULT_GRAPH_SIZE * 256, false);
    {
        omni::flow::profile::ScopeTimer _t("voc.build_alloc");
        if (!voc_hg2_runner_build_graph(ctx, gf, speech_feat_c80_t_b, cache_source_t1_b, &wave_t_b, &source_t1_b)) {
            ggml_free(ctx);
            return false;
        }
        if (!ggml_gallocr_alloc_graph(model->galloc, gf)) {
            LOG_ERROR( "voc_hg2_runner_eval_stream: ggml_gallocr_alloc_graph failed\n");
            ggml_free(ctx);
            return false;
        }
    }]=])
omni_replace_required(t2w "${voc_alloc_block}" [=[    ggml_backend_sched_t voc_sched = omni_voc_get_sched(model);
    bool use_sched = false;
    ggml_cgraph * gf = ggml_new_graph_custom(ctx, GGML_DEFAULT_GRAPH_SIZE * 256, false);
    {
        omni::flow::profile::ScopeTimer _t("voc.build_alloc");
        if (!voc_hg2_runner_build_graph(ctx, gf, speech_feat_c80_t_b, cache_source_t1_b, &wave_t_b, &source_t1_b)) {
            ggml_free(ctx);
            return false;
        }
        const int n_nodes = ggml_graph_n_nodes(gf);
        use_sched = voc_sched && (n_nodes > 0) && (n_nodes * 2 <= GGML_DEFAULT_GRAPH_SIZE * 4);
        if (use_sched) {
            ggml_backend_sched_reset(voc_sched);
            auto assign_unalloc_leaf = [&](ggml_tensor * t) {
                while (t && t->view_src) {
                    t = t->view_src;
                }
                if (t && t->op == GGML_OP_NONE && t->buffer == nullptr) {
                    ggml_backend_sched_set_tensor_backend(voc_sched, t, model->backend);
                }
            };
            for (int i = 0; i < n_nodes; ++i) {
                ggml_tensor * node = ggml_graph_node(gf, i);
                if (!node) {
                    continue;
                }
                assign_unalloc_leaf(node->view_src);
                for (int j = 0; j < GGML_MAX_SRC; ++j) {
                    assign_unalloc_leaf(node->src[j]);
                }
            }
            if (!ggml_backend_sched_alloc_graph(voc_sched, gf)) {
                LOG_ERROR( "voc_hg2_runner_eval_stream: ggml_backend_sched_alloc_graph failed\n");
                ggml_free(ctx);
                return false;
            }
        } else {
            if (!ggml_gallocr_alloc_graph(model->galloc, gf)) {
                LOG_ERROR( "voc_hg2_runner_eval_stream: ggml_gallocr_alloc_graph failed\n");
                ggml_free(ctx);
                return false;
            }
        }
    }]=])

# In-place reset and resident prompt_cache.gguf reuse in Token2Mel / flowGGUFModelRunner.

set(t2m_alloc_end [=[        if (!ggml_gallocr_alloc_graph(sess_->galloc, gf_alloc)) {
            sess_->clear();
            return false;
        }
    }
    std::vector<float> spk_cb;]=])
omni_replace_required(t2w "${t2m_alloc_end}" [=[        if (!ggml_gallocr_alloc_graph(sess_->galloc, gf_alloc)) {
            sess_->clear();
            return false;
        }
    } else {
        if (std::shared_ptr<flow_matching::fmCausalConditionalCFM> dec = loader_.decoder()) {
            dec->reset_stream_state();
        }
        sess_->temperature = temperature;
    }
    std::vector<float> spk_cb;]=])

set(t2m_warmup_guard [=[    if (runner_backend_is_device(loader_.backend())) {
        const int32_t        pad_token = 4218;]=])
omni_replace_required(t2w "${t2m_warmup_guard}" [=[    if (need_rebuild && runner_backend_is_device(loader_.backend())) {
        const int32_t        pad_token = 4218;]=])

set(t2m_dtor_start "Token2Mel::~Token2Mel() {")
omni_replace_required(t2w "${t2m_dtor_start}" [=[struct OmniCachedPromptCache {
    std::string path;
    omni::flow::flowStreamCacheHost cache_host;
    std::vector<float> spk_bc;
    int64_t B = 0;
    int n_timesteps = 0;
    float temperature = 1.0f;
};
static std::mutex g_t2m_prompt_cache_mtx;
static std::unordered_map<const omni::flow::Token2Mel*, std::shared_ptr<const OmniCachedPromptCache>> g_t2m_prompt_caches;

static void omni_erase_t2m_prompt_cache(const omni::flow::Token2Mel* self) {
    std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
    g_t2m_prompt_caches.erase(self);
}

Token2Mel::~Token2Mel() {
    omni_erase_t2m_prompt_cache(this);]=])

set(t2m_load_reset [=[bool Token2Mel::load_model(const std::string & encoder_gguf,
                           const std::string & flow_matching_gguf,
                           const std::string & flow_extra_gguf,
                           const std::string & device,
                           int                 threads,
                           const std::string & coreml_model_path) {
    // 用于加载三段GGUF并初始化runner(失败时回退到cpu)
    reset_stream();]=])
omni_replace_required(t2w "${t2m_load_reset}" [=[bool Token2Mel::load_model(const std::string & encoder_gguf,
                           const std::string & flow_matching_gguf,
                           const std::string & flow_extra_gguf,
                           const std::string & device,
                           int                 threads,
                           const std::string & coreml_model_path) {
    // 用于加载三段GGUF并初始化runner(失败时回退到cpu)
    omni_erase_t2m_prompt_cache(this);
    reset_stream();]=])

set(t2m_start_prompt_cache [=[bool Token2Mel::start_stream_with_prompt_cache_gguf(const std::string & prompt_cache_gguf_path,
                                                    int                 n_timesteps,
                                                    float               temperature) {
    // 用于从prompt_cache.gguf恢复缓存并初始化runner状态
    reset_stream();
    if (!model_loaded_) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: model not loaded\n");
        return false;
    }

    flowStreamCacheHost cache_host;
    std::vector<float>  spk_bc;
    int64_t             B         = 0;
    int                 n_ts_file = 0;
    float               temp_file = 1.0f;
    if (!t2m_load_prompt_cache_gguf(prompt_cache_gguf_path, cache_host, spk_bc, B, n_ts_file, temp_file)) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: failed to load cache gguf: %s\n",
                     prompt_cache_gguf_path.c_str());
        return false;
    }
    if (B != 1) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: only B=1 is supported (got %lld)\n",
                     (long long) B);
        return false;
    }

    const int   use_nt   = (n_timesteps > 0) ? n_timesteps : n_ts_file;
    const float use_temp = (temperature > 0.0f) ? temperature : temp_file;

    n_timesteps_ = use_nt;
    temperature_ = use_temp;
    spk_bc_      = spk_bc;

    if (backend_kind_ == Backend::ANE) {
        // ANE 路径：encoder-only graph 走 GGUF；DiT × n_timesteps 走 ANE。
        // 不调用 init_from_host_caches（那会建 GGUF inference graph 占内存却用不上），
        // 直接把 cache_host 的 conformer 部分塞给 cache_in_ 给后续 encoder-only 用。
        cache_in_.clear();
        cache_in_.conformer_cnn_cache = cache_host.conformer_cnn_cache;
        cache_in_.conformer_cnn_ne    = cache_host.conformer_cnn_ne;
        cache_in_.conformer_att_cache = cache_host.conformer_att_cache;
        cache_in_.conformer_att_ne    = cache_host.conformer_att_ne;
        cache_in_.n_timesteps         = use_nt;
        if (!start_stream_ane_(cache_host)) {
            LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: start_stream_ane_ failed\n");
            return false;
        }
        stream_started_ = true;
        return true;
    }

    if (!runner_.init_from_host_caches(cache_host, spk_bc.data(), B, use_nt, use_temp)) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: runner.init_from_host_caches failed\n");
        return false;
    }

    cache_in_.clear();
    stream_started_ = true;
    return true;
}]=])
omni_replace_required(t2w "${t2m_start_prompt_cache}" [=[bool Token2Mel::start_stream_with_prompt_cache_gguf(const std::string & prompt_cache_gguf_path,
                                                    int                 n_timesteps,
                                                    float               temperature) {
    // 用于从prompt_cache.gguf恢复缓存并初始化runner状态（常驻缓存，避免反复拆图和磁盘重读）
    if (!model_loaded_) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: model not loaded\n");
        return false;
    }
    stream_started_ = false;
    cache_in_.clear();
    if (backend_kind_ == Backend::ANE) {
        reset_stream();
    }

    std::shared_ptr<const OmniCachedPromptCache> cached;
    {
        std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
        auto it = g_t2m_prompt_caches.find(this);
        if (it != g_t2m_prompt_caches.end() && it->second && it->second->path == prompt_cache_gguf_path) {
            cached = it->second;
        }
    }
    if (!cached) {
        auto loaded = std::make_shared<OmniCachedPromptCache>();
        if (!t2m_load_prompt_cache_gguf(prompt_cache_gguf_path, loaded->cache_host, loaded->spk_bc, loaded->B,
                                        loaded->n_timesteps, loaded->temperature)) {
            LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: failed to load cache gguf: %s\n",
                         prompt_cache_gguf_path.c_str());
            reset_stream();
            return false;
        }
        if (loaded->B != 1) {
            LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: only B=1 is supported (got %lld)\n",
                         (long long) loaded->B);
            reset_stream();
            return false;
        }
        loaded->path = prompt_cache_gguf_path;
        {
            std::lock_guard<std::mutex> lock(g_t2m_prompt_cache_mtx);
            g_t2m_prompt_caches[this] = loaded;
        }
        cached = std::move(loaded);
    }

    const int   use_nt   = (n_timesteps > 0) ? n_timesteps : cached->n_timesteps;
    const float use_temp = (temperature > 0.0f) ? temperature : cached->temperature;

    n_timesteps_ = use_nt;
    temperature_ = use_temp;
    spk_bc_      = cached->spk_bc;

    if (backend_kind_ == Backend::ANE) {
        cache_in_.conformer_cnn_cache = cached->cache_host.conformer_cnn_cache;
        cache_in_.conformer_cnn_ne    = cached->cache_host.conformer_cnn_ne;
        cache_in_.conformer_att_cache = cached->cache_host.conformer_att_cache;
        cache_in_.conformer_att_ne    = cached->cache_host.conformer_att_ne;
        cache_in_.n_timesteps         = use_nt;
        if (!start_stream_ane_(cached->cache_host)) {
            LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: start_stream_ane_ failed\n");
            return false;
        }
        stream_started_ = true;
        return true;
    }

    if (!runner_.init_from_host_caches(cached->cache_host, cached->spk_bc.data(), cached->B, use_nt, use_temp)) {
        LOG_ERROR( "Token2Mel.start_stream_with_prompt_cache_gguf: runner.init_from_host_caches failed\n");
        reset_stream();
        return false;
    }

    cache_in_.clear();
    stream_started_ = true;
    return true;
}]=])

# Runtime FP16 weight conversion on Metal for FlowMatching & UpsampleEncoder.
omni_replace_required(t2w "#ifndef LOG_INFO\n#define LOG_INFO(...) \\\n    do {              \\\n    } while (0)\n#endif\n#endif\n\nnamespace omni {" [=[#ifndef LOG_INFO
#define LOG_INFO(...) \
    do {              \
    } while (0)
#endif
#endif

template <typename OffsetMap>
static bool omni_load_gguf_tensors(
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
        if (!t || t->name[0] == '\0') continue;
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
            } else {
                staging.resize(nbytes);
                fin.read(reinterpret_cast<char*>(staging.data()), static_cast<std::streamsize>(nbytes));
                ggml_backend_tensor_set(t, staging.data(), 0, nbytes);
            }
            if (!fin) {
                LOG_ERROR("%s: read failed for tensor: %s\n", tag, t->name);
                return false;
            }
        }
    }
    if (n_fp16 > 0) {
        std::fprintf(stderr, "%s: converted %zu tensors to FP16\n", tag, n_fp16);
    }
    return true;
}

namespace omni {]=])

set(fm_load_body [=[    tensors_.reserve(static_cast<size_t>(n_tensors));
    std::vector<ggml_tensor *> to_load;
    to_load.reserve(static_cast<size_t>(n_tensors));
    for (int64_t i = 0; i < n_tensors; ++i) {
        const char * name = gguf_get_tensor_name(ctx_gguf_, i);
        if (!name) {
            continue;
        }
        ggml_tensor * meta_tensor = ggml_get_tensor(ctx_meta_, name);
        if (!meta_tensor) {
            LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: missing meta tensor: %s\n", name);
            return false;
        }
        ggml_tensor * data_tensor = ggml_dup_tensor(ctx_data_, meta_tensor);
        ggml_set_name(data_tensor, name);
        tensors_.emplace(std::string(name), data_tensor);
        to_load.push_back(data_tensor);
    }
    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend_);
    buf_weights_                    = ggml_backend_alloc_ctx_tensors_from_buft(ctx_data_, buft);
    if (!buf_weights_) {
        LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: backend weight alloc failed\n");
        return false;
    }
    ggml_backend_buffer_set_usage(buf_weights_, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    std::ifstream fin(gguf_path, std::ios::binary);
    if (!fin) {
        LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: failed to open file stream: %s\n", gguf_path.c_str());
        return false;
    }
    std::vector<uint8_t> staging;
    for (ggml_tensor * t : to_load) {
        if (!t || !t->name) {
            continue;
        }
        const auto it = offsets.find(std::string(t->name));
        if (it == offsets.end()) {
            LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: missing offset for tensor: %s\n", t->name);
            return false;
        }
        const size_t off = it->second;
        fin.seekg(static_cast<std::streamoff>(off), std::ios::beg);
        if (!fin) {
            LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: seek failed for tensor: %s\n", t->name);
            return false;
        }
        const size_t nbytes = ggml_nbytes(t);
        if (ggml_backend_buft_is_host(buft)) {
            fin.read(reinterpret_cast<char *>(t->data), static_cast<std::streamsize>(nbytes));
        } else {
            staging.resize(nbytes);
            fin.read(reinterpret_cast<char *>(staging.data()), static_cast<std::streamsize>(nbytes));
            ggml_backend_tensor_set(t, staging.data(), 0, nbytes);
        }
        if (!fin) {
            LOG_ERROR( "fmFlowMatchingModelLoaderGGUF: read failed for tensor: %s\n", t->name);
            return false;
        }
    }]=])
omni_replace_required(t2w "${fm_load_body}" [=[    if (!omni_load_gguf_tensors("fmFlowMatchingModelLoaderGGUF",
                                ctx_gguf_, ctx_meta_, ctx_data_, backend_,
                                gguf_path, offsets, tensors_, buf_weights_,
                                /*fp16_weights_only=*/false)) {
        return false;
    }]=])

set(fm_fused_qkv_body [=[    const int64_t D    = static_cast<int64_t>(dim);
    const int64_t D3   = 3 * D;
    const size_t   es  = sizeof(float);
    const size_t   w_elems = static_cast<size_t>(D * D3);
    const size_t   b_elems = static_cast<size_t>(D3);
    ggml_init_params fused_params{};
    fused_params.mem_size   = static_cast<size_t>(2 * depth + 1) * ggml_tensor_overhead();
    fused_params.mem_buffer = nullptr;
    fused_params.no_alloc   = true;
    ctx_fused_              = ggml_init(fused_params);
    if (!ctx_fused_) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_init(ctx_fused) failed\n");
        return false;
    }
    fused_qkv_.assign(static_cast<size_t>(depth), fmFusedQKV{});
    for (int i = 0; i < depth; ++i) {
        ggml_tensor * w = ggml_new_tensor_2d(ctx_fused_, GGML_TYPE_F32, D, D3);
        ggml_tensor * b = ggml_new_tensor_1d(ctx_fused_, GGML_TYPE_F32, D3);
        if (!w || !b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_new_tensor_{1d,2d} failed at block %d\n", i);
            return false;
        }
        const std::string tag_w = "fm.fused_qkv.w." + std::to_string(i);
        const std::string tag_b = "fm.fused_qkv.b." + std::to_string(i);
        ggml_set_name(w, tag_w.c_str());
        ggml_set_name(b, tag_b.c_str());
        fused_qkv_[static_cast<size_t>(i)] = fmFusedQKV{ w, b };
    }
    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend_);
    buf_fused_                       = ggml_backend_alloc_ctx_tensors_from_buft(ctx_fused_, buft);
    if (!buf_fused_) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: alloc_ctx_tensors_from_buft failed\n");
        return false;
    }
    ggml_backend_buffer_set_usage(buf_fused_, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    std::vector<float> host_w(w_elems);
    std::vector<float> host_b(b_elems);
    const size_t seg_w = static_cast<size_t>(D * D);  // per-(q|k|v) weight slab in floats
    for (int i = 0; i < depth; ++i) {
        const std::string prefix = "estimator.blocks." + std::to_string(i) + ".attn.";
        ggml_tensor * q_w = get_tensor(prefix + "to_q.weight");
        ggml_tensor * k_w = get_tensor(prefix + "to_k.weight");
        ggml_tensor * v_w = get_tensor(prefix + "to_v.weight");
        ggml_tensor * q_b = get_tensor(prefix + "to_q.bias");
        ggml_tensor * k_b = get_tensor(prefix + "to_k.bias");
        ggml_tensor * v_b = get_tensor(prefix + "to_v.bias");
        if (!q_w || !k_w || !v_w || !q_b || !k_b || !v_b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: missing src tensor at block %d\n", i);
            return false;
        }
        auto shape_ok = [D](const ggml_tensor * t, int ndim_expected) {
            if (!t || t->type != GGML_TYPE_F32) return false;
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
        ggml_backend_tensor_get(q_w, host_w.data() + 0 * seg_w, 0, seg_w * es);
        ggml_backend_tensor_get(k_w, host_w.data() + 1 * seg_w, 0, seg_w * es);
        ggml_backend_tensor_get(v_w, host_w.data() + 2 * seg_w, 0, seg_w * es);
        ggml_backend_tensor_get(q_b, host_b.data() + 0 * D, 0, D * es);
        ggml_backend_tensor_get(k_b, host_b.data() + 1 * D, 0, D * es);
        ggml_backend_tensor_get(v_b, host_b.data() + 2 * D, 0, D * es);
        ggml_tensor * w = fused_qkv_[static_cast<size_t>(i)].weight;
        ggml_tensor * b = fused_qkv_[static_cast<size_t>(i)].bias;
        ggml_backend_tensor_set(w, host_w.data(), 0, w_elems * es);
        ggml_backend_tensor_set(b, host_b.data(), 0, b_elems * es);
    }]=])
omni_replace_required(t2w "${fm_fused_qkv_body}" [=[    ggml_tensor * q0 = get_tensor("estimator.blocks.0.attn.to_q.weight");
    const ggml_type w_type = (q0 && q0->type == GGML_TYPE_F16) ? GGML_TYPE_F16 : GGML_TYPE_F32;
    const size_t w_es = ggml_type_size(w_type);
    const int64_t D    = static_cast<int64_t>(dim);
    const int64_t D3   = 3 * D;
    const size_t   es  = sizeof(float);
    const size_t   w_elems = static_cast<size_t>(D * D3);
    const size_t   b_elems = static_cast<size_t>(D3);
    ggml_init_params fused_params{};
    fused_params.mem_size   = static_cast<size_t>(2 * depth + 1) * ggml_tensor_overhead();
    fused_params.mem_buffer = nullptr;
    fused_params.no_alloc   = true;
    ctx_fused_              = ggml_init(fused_params);
    if (!ctx_fused_) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_init(ctx_fused) failed\n");
        return false;
    }
    fused_qkv_.assign(static_cast<size_t>(depth), fmFusedQKV{});
    for (int i = 0; i < depth; ++i) {
        ggml_tensor * w = ggml_new_tensor_2d(ctx_fused_, w_type, D, D3);
        ggml_tensor * b = ggml_new_tensor_1d(ctx_fused_, GGML_TYPE_F32, D3);
        if (!w || !b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: ggml_new_tensor_{1d,2d} failed at block %d\n", i);
            return false;
        }
        const std::string tag_w = "fm.fused_qkv.w." + std::to_string(i);
        const std::string tag_b = "fm.fused_qkv.b." + std::to_string(i);
        ggml_set_name(w, tag_w.c_str());
        ggml_set_name(b, tag_b.c_str());
        fused_qkv_[static_cast<size_t>(i)] = fmFusedQKV{ w, b };
    }
    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend_);
    buf_fused_                       = ggml_backend_alloc_ctx_tensors_from_buft(ctx_fused_, buft);
    if (!buf_fused_) {
        LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: alloc_ctx_tensors_from_buft failed\n");
        return false;
    }
    ggml_backend_buffer_set_usage(buf_fused_, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    std::vector<uint8_t> host_w(w_elems * w_es);
    std::vector<float> host_b(b_elems);
    const size_t seg_w_bytes = static_cast<size_t>(D * D) * w_es;
    for (int i = 0; i < depth; ++i) {
        const std::string prefix = "estimator.blocks." + std::to_string(i) + ".attn.";
        ggml_tensor * q_w = get_tensor(prefix + "to_q.weight");
        ggml_tensor * k_w = get_tensor(prefix + "to_k.weight");
        ggml_tensor * v_w = get_tensor(prefix + "to_v.weight");
        ggml_tensor * q_b = get_tensor(prefix + "to_q.bias");
        ggml_tensor * k_b = get_tensor(prefix + "to_k.bias");
        ggml_tensor * v_b = get_tensor(prefix + "to_v.bias");
        if (!q_w || !k_w || !v_w || !q_b || !k_b || !v_b) {
            LOG_ERROR("fmFlowMatchingModelLoaderGGUF::build_fused_qkv: missing src tensor at block %d\n", i);
            return false;
        }
        auto shape_ok = [D, w_type](const ggml_tensor * t, int ndim_expected) {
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
        ggml_tensor * w = fused_qkv_[static_cast<size_t>(i)].weight;
        ggml_tensor * b = fused_qkv_[static_cast<size_t>(i)].bias;
        ggml_backend_tensor_set(w, host_w.data(), 0, w_elems * w_es);
        ggml_backend_tensor_set(b, host_b.data(), 0, b_elems * es);
    }]=])

set(ue_load_body [=[    tensors_.reserve((size_t) n_tensors);
    std::vector<ggml_tensor *> to_load;
    to_load.reserve((size_t) n_tensors);
    for (int64_t i = 0; i < n_tensors; ++i) {
        const char * name = gguf_get_tensor_name(ctx_gguf_, i);
        if (!name) {
            continue;
        }
        ggml_tensor * meta_tensor = ggml_get_tensor(ctx_meta_, name);
        if (!meta_tensor) {
            LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: missing meta tensor: %s\n", name);
            return false;
        }
        ggml_tensor * data_tensor = ggml_dup_tensor(ctx_data_, meta_tensor);
        ggml_set_name(data_tensor, name);
        tensors_.emplace(std::string(name), data_tensor);
        to_load.push_back(data_tensor);
    }
    ggml_backend_buffer_type_t buft     = ggml_backend_get_default_buffer_type(backend_);
    buf_weights_                        = ggml_backend_alloc_ctx_tensors_from_buft(ctx_data_, buft);
    if (!buf_weights_) {
        LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: backend weight alloc failed\n");
        return false;
    }
    ggml_backend_buffer_set_usage(buf_weights_, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    std::ifstream fin(gguf_path, std::ios::binary);
    if (!fin) {
        LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: failed to open file stream: %s\n", gguf_path.c_str());
        return false;
    }
    std::vector<uint8_t> staging;
    for (ggml_tensor * t : to_load) {
        if (!t || t->name[0] == '\0') {
            continue;
        }
        const auto it = offsets.find(std::string(t->name));
        if (it == offsets.end()) {
            LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: missing offset for tensor: %s\n", t->name);
            return false;
        }
        const size_t off = it->second;
        fin.seekg((std::streamoff) off, std::ios::beg);
        if (!fin) {
            LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: seek failed for tensor: %s\n", t->name);
            return false;
        }
        const size_t nbytes = ggml_nbytes(t);
        if (ggml_backend_buft_is_host(buft)) {
            fin.read(reinterpret_cast<char *>(t->data), (std::streamsize) nbytes);
        } else {
            staging.resize(nbytes);
            fin.read(reinterpret_cast<char *>(staging.data()), (std::streamsize) nbytes);
            backend_tensor_set(backend_, t, staging.data(), nbytes);
        }
        if (!fin) {
            LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: read failed for tensor: %s\n", t->name);
            return false;
        }
    }]=])
omni_replace_required(t2w "${ue_load_body}" [=[    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(backend_);
    if (!omni_load_gguf_tensors("ueUpsampleEncoderModelLoaderGGUF",
                                ctx_gguf_, ctx_meta_, ctx_data_, backend_,
                                gguf_path, offsets, tensors_, buf_weights_,
                                /*fp16_weights_only=*/true)) {
        return false;
    }]=])

set(staged_t2w "${CMAKE_CURRENT_BINARY_DIR}/token2wav_private_overlay.cpp")
file(GENERATE OUTPUT "${staged_t2w}" CONTENT "#include \"${bridge_dir}/vocoder_start.hpp\"\n#include <cstdlib>\n#include <mutex>\n#include <string_view>\n#include <unordered_map>\nnamespace {\nbool omni_t2w_fp16_enabled() {\n    const char* env = std::getenv(\"OMNI_T2W_FP16\");\n    return !env || std::string_view(env) != \"0\";\n}\nbool omni_ends_with_weight(const char* name) {\n    if (!name) return false;\n    const std::string_view sv(name);\n    constexpr std::string_view suffix = \".weight\";\n    return sv.size() >= suffix.size() && sv.compare(sv.size() - suffix.size(), suffix.size(), suffix) == 0;\n}\n}\n${t2w}")
list(REMOVE_ITEM upstream_sources "${t2w_relative}")
list(APPEND staged_omni_extra_sources "${staged_t2w}")
