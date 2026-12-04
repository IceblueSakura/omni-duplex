// Measurement client of the stock duplex API. No inference code is copied or patched.
#include "omni.h"
#include "common.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <unistd.h>

using json = nlohmann::json;
namespace fs = std::filesystem;
static FILE* events;
static std::mutex writer;
static void emit(json e) {
    std::lock_guard<std::mutex> lock(writer);
    std::fprintf(events, "%s\n", e.dump().c_str()); std::fflush(events);
}
int main(int argc, char** argv) {
    // MODEL REF OUT INPUT... (one second per input; the caller controls pacing).
    if (argc < 5) return 2;
    std::vector<OmniDuplexFrame> frames;
    bool visual = false;
    for (int i = 4; i < argc; ++i) {
        if (std::string(argv[i]) == "--image") {
            if (frames.empty() || !frames.back().img_fname.empty() || ++i == argc) return 2;
            frames.back().img_fname = argv[i]; frames.back().max_slice_nums = 1;
            visual = true;
        } else {
            auto& f = frames.emplace_back(); f.aud_fname = argv[i]; f.user_seq = frames.size();
        }
    }
    events = fdopen(dup(STDOUT_FILENO), "w");
    if (!events || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 2;
    common_params params;
    fs::path root = fs::path(argv[1]).parent_path();
    params.model.path = argv[1]; params.apm_model = (root / "audio/MiniCPM-o-4_5-audio-F16.gguf").string();
    params.tts_model = (root / "tts/MiniCPM-o-4_5-tts-F16.gguf").string();
    if (visual) params.vpm_model = (root / "vision/MiniCPM-o-4_5-vision-F16.gguf").string();
    params.n_ctx = 4096; params.n_predict = 32; params.n_gpu_layers = 99;
    params.sampling.seed = 42; params.cpuparams.n_threads = 4;
    if (const char* dit = std::getenv("AB_DIT_MODEL")) params.token2wav_coreml_model_path = dit;
    common_init(); fs::create_directories(argv[3]);
    auto* ctx = omni_init(&params, visual ? 2 : 1, true, (root / "tts").string(), -1, "gpu:0", true, nullptr, nullptr, argv[3]);
    if (!ctx || (visual && !ctx->ctx_vision) || !ctx->token2wav_initialized || ctx->use_python_token2wav) return 1;
    ctx->async = true; ctx->force_listen_count = 0; ctx->sliding_window_config.mode = "off";
    ctx->ref_audio_path = argv[2];
    ctx->audio_output_cb = [](const float* pcm, int n, int rate, bool final) {
        if (rate != 24000 || n <= 0) std::_Exit(3);
        emit({{"event","audio"},{"frames",n},{"final",final},
              {"nonzero", std::any_of(pcm, pcm+n, [](float f){return std::isfinite(f) && f != 0;})}});
    };
    if (!omni_duplex_session_begin(ctx, argv[2], argv[3])) return 1;
    emit({{"event","ready"}});
    const int count = static_cast<int>(frames.size());
    std::thread results([&]{
        for (int i=1; i<=count; ++i) {
            OmniDuplexFrameResult r;
            bool got = omni_duplex_wait_next_frame(ctx, &r, 30000);
            if (!got || r.user_seq != i || !r.ok) {
                emit({{"event","frame_error"},{"expected",i},{"got",got},{"id",r.user_seq},{"ok",r.ok}});
                // Optional diagnostic only: distinguish a failed frame from
                // a worker crash. Never reinterpret this as a valid decision.
                if (got && r.user_seq == i && std::getenv("AB_OBSERVE_FRAME_ERRORS")) continue;
                std::_Exit(4);
            }
            emit({{"event","decision"},{"id",i},{"decision",r.is_speak ? "Speak":"Listen"},{"text",r.text}});
        }
    });
    int next=1;
    for (std::string op; next<=count && std::getline(std::cin,op);) {
        if (op=="interrupt") {
            // Native break signal, not HTTP endpoint latency. Do not write
            // the LLM thread's non-atomic current_turn_ended from this client.
            ctx->break_event = true;
            { std::lock_guard<std::mutex> lock(ctx->text_mtx); ctx->text_queue.clear(); ctx->text_done_flag=true; }
            ctx->text_cv.notify_all(); emit({{"event","interrupted"}});
        } else if (op=="next") {
            if (omni_duplex_push_frame(ctx,frames[next-1])!=next) std::_Exit(5);
            ++next;
        } else std::_Exit(6);
    }
    results.join(); omni_duplex_session_end(ctx);
    if (!omni_duplex_drain_tts_audio(ctx)) return 1;
    omni_free(ctx); emit({{"event","closed"}});
}
