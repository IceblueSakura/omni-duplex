function(omni_replace_region var start_marker end_marker replacement)
    string(FIND "${${var}}" "${start_marker}" start_pos)
    if(start_pos EQUAL -1)
        message(FATAL_ERROR "Pinned token2wav seam start not found: ${start_marker}")
    endif()
    string(SUBSTRING "${${var}}" ${start_pos} -1 tail_str)
    string(FIND "${tail_str}" "${end_marker}" rel_end)
    if(rel_end EQUAL -1)
        message(FATAL_ERROR "Pinned token2wav seam end not found: ${end_marker}")
    endif()
    string(SUBSTRING "${${var}}" 0 ${start_pos} prefix_str)
    string(SUBSTRING "${tail_str}" ${rel_end} -1 suffix_str)
    set(${var} "${prefix_str}${replacement}${suffix_str}" PARENT_SCOPE)
endfunction()

set(t2w_relative "token2wav/token2wav-impl.cpp")
set(t2w_source "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/${t2w_relative}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${t2w_source}")
file(READ "${t2w_source}" t2w)

omni_replace_required(t2w "#ifndef LOG_INFO\n#define LOG_INFO(...) \\\n    do {              \\\n    } while (0)\n#endif\n#endif\n\nnamespace omni {" [=[#ifndef LOG_INFO
#define LOG_INFO(...) \
    do {              \
    } while (0)
#endif
#endif

#include "staged-token2wav.inc"

namespace omni {]=])

# CPU HiFi-GAN AMX/BLAS scheduler + thread tuning.
omni_replace_required(t2w [=[    if (!hg_backend_is_device(backend) && num_threads > 1) {
        ggml_backend_cpu_set_n_threads(backend, num_threads);
        std::fprintf(stderr, "voc_hg2_model: CPU backend using %d threads\n", num_threads);
    }]=] [=[    const int cpu_threads = !hg_backend_is_device(backend) ? omni_voc_cpu_threads(num_threads) : num_threads;
    if (!hg_backend_is_device(backend) && cpu_threads > 1) {
        ggml_backend_cpu_set_n_threads(backend, cpu_threads);
        std::fprintf(stderr, "voc_hg2_model: CPU backend using %d threads\n", cpu_threads);
    }]=])

omni_replace_required(t2w [=[    if (!galloc) {
        LOG_ERROR( "voc_hg2_model_init_from_gguf: failed to create gallocr\n");
        voc_hg2_model_free();
        return false;
    }

    // 释放模型资源
    return true;]=] [=[    if (!galloc) {
        LOG_ERROR( "voc_hg2_model_init_from_gguf: failed to create gallocr\n");
        voc_hg2_model_free();
        return false;
    }
    if (!hg_backend_is_device(backend)) {
        omni_voc_init_sched(this, backend, cpu_threads);
    }

    // 释放模型资源
    return true;]=])

omni_replace_required(t2w "void voc_hg2_model::voc_hg2_model_free() {\n    weights_owner.reset();"
    "void voc_hg2_model::voc_hg2_model_free() {\n    omni_voc_free_sched(this);\n    weights_owner.reset();")

omni_replace_region(t2w
    "    ggml_cgraph * gf = ggml_new_graph_custom(ctx, GGML_DEFAULT_GRAPH_SIZE * 256, false);\n    {\n        omni::flow::profile::ScopeTimer _t(\"voc.build_alloc\");"
    "\n    {\n        omni::flow::profile::ScopeTimer _t(\"voc.upload\");"
    [=[    ggml_backend_sched_t voc_sched = nullptr;
    bool use_sched = false;
    ggml_cgraph * gf = ggml_new_graph_custom(ctx, GGML_DEFAULT_GRAPH_SIZE * 256, false);
    {
        omni::flow::profile::ScopeTimer _t("voc.build_alloc");
        if (!voc_hg2_runner_build_graph(ctx, gf, speech_feat_c80_t_b, cache_source_t1_b, &wave_t_b, &source_t1_b) ||
            !omni_voc_alloc_graph(model, gf, use_sched, voc_sched)) {
            ggml_free(ctx);
            return false;
        }
    }]=])

omni_replace_required(t2w "omni::flow::profile::ScopeTimer _t(\"voc.compute\");\n        const ggml_status st = ggml_backend_graph_compute(model->backend, gf);"
    "omni::flow::profile::ScopeTimer _t(\"voc.compute\");\n        const ggml_status st = omni_voc_compute_graph(model, gf, use_sched, voc_sched);")

# In-place reset and resident prompt_cache.gguf reuse in Token2Mel / flowGGUFModelRunner.
omni_replace_required(t2w [=[        if (!ggml_gallocr_alloc_graph(sess_->galloc, gf_alloc)) {
            sess_->clear();
            return false;
        }
    }
    std::vector<float> spk_cb;]=] [=[        if (!ggml_gallocr_alloc_graph(sess_->galloc, gf_alloc)) {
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

omni_replace_required(t2w "    if (runner_backend_is_device(loader_.backend())) {\n        const int32_t        pad_token = 4218;"
    "    if (need_rebuild && runner_backend_is_device(loader_.backend())) {\n        const int32_t        pad_token = 4218;")

omni_replace_required(t2w "Token2Mel::~Token2Mel() {"
    "Token2Mel::~Token2Mel() {\n    omni_erase_t2m_prompt_cache(this);")

omni_replace_required(t2w [=[    // 用于加载三段GGUF并初始化runner(失败时回退到cpu)
    reset_stream();]=] [=[    // 用于加载三段GGUF并初始化runner(失败时回退到cpu)
    omni_erase_t2m_prompt_cache(this);
    reset_stream();]=])

omni_replace_region(t2w
    "bool Token2Mel::start_stream_with_prompt_cache_gguf(const std::string & prompt_cache_gguf_path,"
    "\nbool Token2Mel::ensure_ready_for_infer() const {"
    [=[bool Token2Mel::start_stream_with_prompt_cache_gguf(const std::string & prompt_cache_gguf_path,
                                                    int                 n_timesteps,
                                                    float               temperature) {
    // 用于从prompt_cache.gguf恢复缓存并初始化runner状态（常驻缓存，避免反复拆图和磁盘重读）
    if (!model_loaded_) {
        LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: model not loaded\n");
        return false;
    }
    stream_started_ = false;
    cache_in_.clear();
    if (backend_kind_ == Backend::ANE) {
        reset_stream();
    }

    auto cached = omni_t2m_get_or_load_prompt_cache(this, prompt_cache_gguf_path, t2m_load_prompt_cache_gguf);
    if (!cached) {
        reset_stream();
        return false;
    }

    const int use_nt = (n_timesteps > 0) ? n_timesteps : cached->n_timesteps;
    const float use_temp = (temperature > 0.0f) ? temperature : cached->temperature;

    n_timesteps_ = use_nt;
    temperature_ = use_temp;
    spk_bc_ = cached->spk_bc;

    if (backend_kind_ == Backend::ANE) {
        cache_in_.conformer_cnn_cache = cached->cache_host.conformer_cnn_cache;
        cache_in_.conformer_cnn_ne = cached->cache_host.conformer_cnn_ne;
        cache_in_.conformer_att_cache = cached->cache_host.conformer_att_cache;
        cache_in_.conformer_att_ne = cached->cache_host.conformer_att_ne;
        cache_in_.n_timesteps = use_nt;
        if (!start_stream_ane_(cached->cache_host)) {
            LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: start_stream_ane_ failed\n");
            return false;
        }
        stream_started_ = true;
        return true;
    }

    if (!runner_.init_from_host_caches(cached->cache_host, cached->spk_bc.data(), cached->B, use_nt, use_temp)) {
        LOG_ERROR("Token2Mel.start_stream_with_prompt_cache_gguf: runner.init_from_host_caches failed\n");
        reset_stream();
        return false;
    }

    cache_in_.clear();
    stream_started_ = true;
    return true;
}
]=])

# Runtime FP16 weight conversion on Metal for FlowMatching & UpsampleEncoder.
omni_replace_region(t2w
    "    tensors_.reserve(static_cast<size_t>(n_tensors));"
    "\n}\n// Phase 2.3: build fused QKV"
    [=[    return omni_load_gguf_tensors("fmFlowMatchingModelLoaderGGUF",
                                  ctx_gguf_, ctx_meta_, ctx_data_, backend_,
                                  gguf_path, offsets, tensors_, buf_weights_,
                                  /*fp16_weights_only=*/false);]=])

omni_replace_region(t2w
    "    const int64_t D    = static_cast<int64_t>(dim);"
    "\n}\n// 按名称获取张量\nggml_tensor * fmFlowMatchingModelLoaderGGUF::get_tensor"
    [=[    return omni_fm_build_fused_qkv(depth, dim, backend_, ctx_fused_, buf_fused_, fused_qkv_,
                                   [this](const std::string& name) { return get_tensor(name); });]=])

omni_replace_region(t2w
    "        LOG_ERROR( \"ueUpsampleEncoderModelLoaderGGUF: failed to init ctx_data\\n\");\n        return false;\n    }\n    tensors_.reserve((size_t) n_tensors);"
    "\n}\n// 按名称获取张量\nggml_tensor * ueUpsampleEncoderModelLoaderGGUF::get_tensor"
    [=[        LOG_ERROR( "ueUpsampleEncoderModelLoaderGGUF: failed to init ctx_data\n");
        return false;
    }
    if (!omni_load_gguf_tensors("ueUpsampleEncoderModelLoaderGGUF",
                                  ctx_gguf_, ctx_meta_, ctx_data_, backend_,
                                  gguf_path, offsets, tensors_, buf_weights_,
                                  /*fp16_weights_only=*/true)) {
        return false;
    }
    if (!ggml_backend_buft_is_host(ggml_backend_get_default_buffer_type(backend_))) {
        ggml_backend_synchronize(backend_);
    }
    return true;]=])

set(staged_t2w "${CMAKE_CURRENT_BINARY_DIR}/token2wav_private_overlay.cpp")
omni_replace_required(t2w [=[        omni::flow::profile::record_ms("token2mel", t2m_ms, is_first);
        omni::flow::profile::record_ms("vocoder", 0.0, is_first);
        omni::flow::profile::record_ms("total", total_ms, is_first);]=] [=[        omni::flow::profile::record_ms("token2mel", t2m_ms, is_first);
        omni::flow::profile::record_ms("vocoder", 0.0, is_first);
        omni::flow::profile::record_ms("total", total_ms, is_first);
        omni_t2w_record_timings(t2m_ms, 0.0, false);]=])
omni_replace_required(t2w [=[    omni::flow::profile::record_ms("token2mel", t2m_ms, is_first);
    omni::flow::profile::record_ms("vocoder", voc_ms, is_first);
    omni::flow::profile::record_ms("total", total_ms, is_first);]=] [=[    omni::flow::profile::record_ms("token2mel", t2m_ms, is_first);
    omni::flow::profile::record_ms("vocoder", voc_ms, is_first);
    omni::flow::profile::record_ms("total", total_ms, is_first);
    omni_t2w_record_timings(t2m_ms, voc_ms, true);]=])
file(GENERATE OUTPUT "${staged_t2w}" CONTENT "${t2w}")
list(REMOVE_ITEM upstream_sources "${t2w_relative}")
list(APPEND staged_omni_extra_sources "${staged_t2w}")
