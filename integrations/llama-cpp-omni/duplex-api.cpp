#define OMNI_DUPLEX_DEFINE_LEGACY_DEFAULTS
#include "omni/duplex.h"
#include "omni/vision_policy.hpp"

#include "model-files.hpp"
#include "staged-backend.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <string_view>
#include <utility>

namespace {
using namespace omni;
using namespace omni::staged;
namespace ev = omni::events;
using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

template<class F> double time_transition(F&& change) {
    const auto start = Clock::now();
    return change() ? elapsed_ms(start) : 0.0;
}

static_assert(OD_VISION_AUDIO_ONLY == static_cast<int>(VisionTier::AudioOnly) &&
              OD_VISION_THROTTLED == static_cast<int>(VisionTier::Throttled) &&
              OD_VISION_FULL == static_cast<int>(VisionTier::Full));
static_assert(OD_PRESSURE_NOMINAL == static_cast<int>(PressureLevel::Nominal) &&
              OD_PRESSURE_FAIR == static_cast<int>(PressureLevel::Fair) &&
              OD_PRESSURE_SERIOUS == static_cast<int>(PressureLevel::Serious) &&
              OD_PRESSURE_CRITICAL == static_cast<int>(PressureLevel::Critical));
static_assert(sizeof(od_vision_event) <= sizeof(od_session_summary));

// Keep the original return-by-value ABI in addition to accepting previously
// compiled callers' option prefixes. New callers use the v2 factory symbols.
struct BundleOptionsV1 {
    size_t struct_size;
    const char *model_path, *reference_audio_path;
    int32_t n_ctx, n_gpu_layers, n_threads;
    const char* token2wav_device;
    od_bundle_progress_cb progress_cb;
    void* progress_user_data;
};

struct SessionOptionsV1 {
    size_t struct_size;
    const char *session_id, *system_prompt;
    int32_t startup_listen, kv_high_water, kv_low_water, overlap_encode;
    float listen_prob_scale;
    int32_t max_new_speak_tokens_per_chunk;
    float llm_temperature, tts_temperature;
};

constexpr auto bundle_v1_size = sizeof(BundleOptionsV1);
constexpr auto session_v1_size = sizeof(SessionOptionsV1);
static_assert(bundle_v1_size == offsetof(od_bundle_options, enable_vision));
static_assert(session_v1_size == offsetof(od_session_options, vision_tier));

template<class V1, class Current> V1 legacy_defaults(Current current) {
    V1 legacy;
    current.struct_size = sizeof legacy;
    std::memcpy(&legacy, &current, sizeof legacy);
    return legacy;
}

template<size_t V1Size, class Options> Options copy_options(const Options* input, Options defaults) {
    size_t size = 0;
    if (input) std::memcpy(&size, input, sizeof size);
    if (size != V1Size && size != sizeof(Options)) throw std::invalid_argument("invalid options struct_size");
    std::memcpy(&defaults, input, size);
    return defaults;
}

// Sorted nonempty samples. Compute ceil(n * percentile / 100) without overflow.
double nearest_rank(const std::vector<double>& samples, std::size_t percentile) {
    const auto n = samples.size();
    return samples[n / 100 * percentile + (n % 100 * percentile + 99) / 100 - 1];
}

thread_local char last_error[512]{};
od_status fail(od_status status, const char* message) noexcept {
    std::snprintf(last_error, sizeof last_error, "%s", message);
    return status;
}

template<class F> od_status protect(F&& fn) noexcept {
    last_error[0] = '\0';
    try { return fn(); }
    catch (const std::invalid_argument& e) { return fail(OD_INVALID_ARGUMENT, e.what()); }
    catch (const std::exception& e) { return fail(OD_ERROR, e.what()); }
    catch (...) { return fail(OD_ERROR, "unknown native exception"); }
}

template<class H, class F> od_status owned(H* handle, F&& fn) noexcept {
    last_error[0] = '\0';
    if (!handle) return fail(OD_INVALID_ARGUMENT, "null handle");
    if (handle->owner != std::this_thread::get_id()) return fail(OD_WRONG_THREAD, "handle belongs to its creating thread");
    return protect(std::forward<F>(fn));
}

bool valid_user_text(std::string_view text) {
    for (size_t i = 0; i < text.size();) {
        const auto lead = static_cast<uint8_t>(text[i++]);
        if (lead == 0) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        const size_t rest = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (text.size() - i < rest) return false;
        // Exclude overlong forms, UTF-16 surrogates and values beyond U+10FFFF.
        const auto first = static_cast<uint8_t>(text[i]);
        if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first >= 0xa0) ||
            (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first >= 0x90)) return false;
        for (size_t j = 0; j < rest; ++j) {
            if ((static_cast<uint8_t>(text[i++]) & 0xc0) != 0x80) return false;
        }
    }
    return true;
}

struct OwnedEvent {
    od_event value{};
    std::string text;
    std::vector<int16_t> pcm;
};

void kv_payload(od_event& event, const std::optional<KvTelemetry>& kv) {
    if (!kv) return;
    event.has_kv = 1;
    event.kv = {kv->used, kv->capacity, kv->system_preserved, kv->dropped_turns, kv->dropped_units,
                kv->revision, kv->rolled_back_units, kv->rolled_back_tokens};
}

od_stage wire_stage(Stage stage) {
    switch (stage) {
        case Stage::Encode: return OD_ENCODE;
        case Stage::LLM: return OD_LLM;
        case Stage::TTS: return OD_TTS;
        case Stage::T2W: return OD_TOKEN2WAV;
    }
    throw std::logic_error("unknown backend stage");
}

const std::vector<FileUnit> memory_input;
constexpr std::size_t event_capacity = 16;
static_assert(OD_PCM_INPUT_FRAMES == OD_PCM_INPUT_HZ && OD_PCM_INPUT_HZ == capture_rate && OD_PCM_OUTPUT_HZ == sample_rate);
} // namespace

struct od_bundle {
    const std::thread::id owner = std::this_thread::get_id();
    ModelBundle weights;
    od_bundle(const BundleConfig& config, const BundleProgress& progress) : weights(config, progress) {}
};

struct od_session {
    const std::thread::id owner = std::this_thread::get_id();
    const std::string id;
    const bool overlap_encode;
    Runtime runtime;
    std::unique_ptr<LlamaBackend> backend;
    std::deque<OwnedEvent> pending;
    OwnedEvent delivered;
    std::optional<std::pair<Id, Epoch>> credit;
    VisionPolicy vision;
    struct VisionUpdate {
        VisionPolicy policy;
        const char* operation = nullptr;
    };
    std::optional<VisionUpdate> pending_vision;
    bool credit_prefetch = false;
    bool finishing = false;
    bool aborted = false;
    bool quarantined = false;
    std::string failure;
    od_session_summary summary{.present = OD_SUMMARY_TOTAL_UNITS | OD_SUMMARY_SPEAK_UNITS |
        OD_SUMMARY_LISTEN_UNITS | OD_SUMMARY_LISTEN_WITH_TAIL_UNITS};
    std::optional<Clock::time_point> first_admitted_at;
    std::vector<double> decision_times, unit_wall_times;

    struct UnitTrace {
        Clock::time_point started_at;
        Epoch epoch = 0;
        od_unit_metrics metrics{};
    };
    std::vector<std::pair<Id, UnitTrace>> traces;
    std::atomic<int> wake_fd{-1};

    static void notify_wake_fd(void* ctx) noexcept {
        auto* self = static_cast<od_session*>(ctx);
        const int fd = self->wake_fd.load(std::memory_order_acquire);
        if (fd >= 0) {
            const std::uint8_t byte = 1;
            (void)::write(fd, &byte, 1);
        }
    }

    UnitTrace& trace_for(Id id) {
        for (auto& [entry_id, trace] : traces) {
            if (entry_id == id) return trace;
        }
        return traces.emplace_back(id, UnitTrace{}).second;
    }
    void erase_trace(Id id) {
        std::erase_if(traces, [id](const auto& entry) { return entry.first == id; });
    }

    od_session(ModelBundle& bundle, std::string identity, const SessionConfig& config, bool overlap, VisionPolicy policy)
        : id(std::move(identity)), overlap_encode(overlap),
          runtime(Config{.input_capacity = 1, .max_jobs = overlap ? 2u : 1u, .allow_faults = true, .rolling = true}),
          backend(std::make_unique<LlamaBackend>(runtime.runtime_id(), memory_input,
              std::numeric_limits<Id>::max(), bundle, config, overlap)), vision(policy) {
        traces.reserve(4);
        backend->set_wake(&od_session::notify_wake_fd, this);
        backend->set_vision_stride(vision.detail().effective_stride);
    }

    ~od_session() {
        wake_fd.store(-1, std::memory_order_release);
        if (backend) backend->set_wake(nullptr, nullptr);
    }

    od_status fail_quarantined() const noexcept {
        return fail(OD_QUARANTINED, failure.empty() ? "session quarantined" : failure.c_str());
    }

    OwnedEvent& emit(od_event_kind kind, Epoch epoch, Id seq = 0) {
        auto& item = pending.emplace_back();
        item.value.kind = kind;
        item.value.epoch = epoch;
        item.value.unit_seq = seq;
        return item;
    }

    VisionUpdate next_vision() const { return pending_vision.value_or(VisionUpdate{vision}); }

    od_vision_event vision_snapshot(double ms = 0, const char* operation = nullptr) const {
        const auto& d = vision.detail();
        return {ms, backend->vision_loaded(), static_cast<od_vision_tier>(d.requested_tier),
                static_cast<od_vision_tier>(d.effective_tier), d.requested_stride, d.effective_stride,
                static_cast<od_pressure_level>(d.pressure), to_string(d.reason), operation};
    }

    od_status flush_vision(double* out_ms = nullptr, bool report_failure = true) {
        if (out_ms) *out_ms = 0;
        if (!pending_vision) return OD_OK;
        if (backend->encode_pending()) return OD_AGAIN;
        // An admitted image-only unit still needs VPM even if a request to
        // disable vision arrives before its Encode dispatch (e.g. prefetch).
        if (pending_vision->policy.detail().effective_stride == 0 && backend->queued_image_only()) return OD_AGAIN;
        const auto update = *std::exchange(pending_vision, std::nullopt);
        const auto before = vision.detail();
        double ms = 0;
        const auto status = protect([&] {
            const auto stride = update.policy.detail().effective_stride;
            if (stride != before.effective_stride) ms = time_transition([&] { return backend->set_vision_stride(stride); });
            vision = update.policy;
            return OD_OK;
        });
        if (out_ms) *out_ms = ms;
        if ((status != OD_OK && report_failure) || (status == OD_OK && (update.operation || ms > 0 || before != vision.detail()))) {
            auto& item = emit(OD_VISION_STATE, runtime.state().epoch);
            item.value.vision = vision_snapshot(ms, update.operation);
            item.value.fault = status;
            item.text = status == OD_OK ? item.value.vision.reason : last_error;
        }
        return status;
    }

    od_status change_vision(VisionUpdate update, const char* operation, double* out_ms = nullptr) {
        if (pending.size() >= event_capacity) return fail(OD_BLOCKED, "poll pending events before issuing another command");
        const auto life = runtime.state().life;
        if (finishing || (life != Life::Uninit && life != Life::Active && life != Life::Draining && life != Life::Suspended)) {
            return fail(OD_BLOCKED, "vision controls unavailable after session close begins");
        }
        update.operation = operation;
        pending_vision = update;
        if (update.policy.request_suspend(life == Life::Active)) apply(ev::BeginSuspend{});
        return flush_vision(out_ms, /*report_failure*/ false);
    }

    void vision_speaking(bool speaking) {
        auto update = next_vision();
        update.policy.set_speaking(speaking);
        pending_vision = update;
    }

    void observe_kv(const std::optional<KvTelemetry>& kv) {
        if (!kv) return;
        summary.present |= OD_SUMMARY_DROPPED_TURNS | OD_SUMMARY_DROPPED_UNITS | OD_SUMMARY_KV_PEAK_USED;
        summary.dropped_turns = kv->dropped_turns;
        summary.dropped_units = kv->dropped_units;
        summary.kv_peak_used = std::max(summary.kv_peak_used, static_cast<uint64_t>(kv->used));
    }

    std::optional<KvTelemetry> maintain_kv() {
        std::optional<KvTelemetry> before_slide;
        auto kv = backend->maintain_kv(&before_slide);
        observe_kv(before_slide);
        observe_kv(kv);
        return kv;
    }

    void record_unit_wall(od_unit_metrics& metrics, double wall) {
        metrics.present |= OD_METRIC_UNIT_WALL | OD_METRIC_RTF;
        metrics.ms_unit_wall = wall;
        metrics.rtf = wall / 1000.0;
        unit_wall_times.push_back(wall);
    }

    void close_summary(od_event& event) {
        summary.total_units = event.admitted;
        if (!decision_times.empty()) {
            std::sort(decision_times.begin(), decision_times.end());
            summary.present |= OD_SUMMARY_DECISION_P50_MS | OD_SUMMARY_DECISION_P95_MS;
            summary.decision_p50_ms = nearest_rank(decision_times, 50);
            summary.decision_p95_ms = nearest_rank(decision_times, 95);
        }
        if (!unit_wall_times.empty()) {
            std::sort(unit_wall_times.begin(), unit_wall_times.end());
            summary.present |= OD_SUMMARY_UNIT_TOTAL_P50_MS | OD_SUMMARY_UNIT_TOTAL_P95_MS;
            summary.unit_total_p50_ms = nearest_rank(unit_wall_times, 50);
            summary.unit_total_p95_ms = nearest_rank(unit_wall_times, 95);
        }
        event.has_summary = 1;
        event.summary = summary;
    }

    void revoke_credit() {
        credit.reset();
        credit_prefetch = false;
        std::erase_if(pending, [](const OwnedEvent& e) { return e.value.kind == OD_INPUT_CREDIT || e.value.kind == OD_INPUT_IDLE; });
    }

    void apply(const Event& event) {
        auto result = runtime.apply(event);
        if (!result.applied()) throw std::logic_error(result.message);
        for (const auto& effect : result.effects) {
            if (const auto* submit = std::get_if<effects::SubmitJob>(&effect)) {
                if (backend->try_submit(submit->token) != SubmitStatus::Accepted) {
                    throw std::runtime_error("native backend rejected a committed job");
                }
                const auto& job = submit->token.job;
                emit(OD_STAGE, job.epoch, job.id).value.stage = wire_stage(job.stage);
            } else if (const auto* retire = std::get_if<effects::JobRetired>(&effect)) {
                backend->retire(retire->token);
            } else if (const auto* cancel = std::get_if<effects::CancelEpoch>(&effect)) {
                backend->notify_cancel(cancel->new_epoch);
                vision_speaking(false);
                if (cancel->cause == ActionKind::UserInterrupt) backend->rollback_unheard(cancel->new_epoch);
                revoke_credit();
                std::erase_if(pending, [](const OwnedEvent& e) {
                    return e.value.kind == OD_DECISION || e.value.kind == OD_AUDIO_PCM || e.value.kind == OD_UNIT_METRICS;
                });
                std::erase_if(traces, [&](const auto& entry) {
                    return entry.second.epoch != 0 && entry.second.epoch < cancel->new_epoch;
                });
            } else if (const auto* accept = std::get_if<effects::AudioAccepted>(&effect)) {
                const auto& pcm = std::get<Pcm>(backend->payload());
                auto& item = emit(OD_AUDIO_PCM, accept->audio.accepted_epoch, accept->audio.id);
                item.value.final = pcm.final;
                item.pcm.reserve(pcm.samples.size());
                for (float sample : pcm.samples) {
                    item.pcm.push_back(static_cast<int16_t>(std::clamp(sample, -1.0f, 1.0f) * 32767));
                }
            }
        }
    }

    void complete(const BackendCompletion& completion) {
        apply(completion_event(completion));
        const auto id = completion.token.job.id;
        const auto stage = completion.token.job.stage;
        const auto& state = runtime.state();
        if (stage == Stage::Encode) {
            // poll_completion joined the worker and apply retired its token.
            // Publish the physical result before advance can dispatch another Encode.
            flush_vision();
            const auto& enc = *backend->encoded();
            auto& trace = trace_for(id);
            if (enc.ms_apm) {
                trace.metrics.present |= OD_METRIC_APM;
                trace.metrics.ms_apm = *enc.ms_apm;
            }
            if (enc.ms_vpm) {
                trace.metrics.present |= OD_METRIC_VPM;
                trace.metrics.ms_vpm = *enc.ms_vpm;
            }
            if (!enc.vision_chunks.empty()) {
                trace.metrics.present |= OD_METRIC_VISION_SLICES;
                trace.metrics.vision_slices = static_cast<int32_t>(enc.vision_chunks.size());
            }
            if (const auto frame = backend->vision_frame(); frame != OD_VISION_FRAME_NONE) {
                trace.metrics.present |= OD_METRIC_VISION_FRAME;
                trace.metrics.vision_frame = frame;
            }
            return;
        }
        if (stage == Stage::LLM) {
            const auto kv = state.life == Life::Active ? maintain_kv() : std::nullopt;
            if (state.life != Life::Active || completion.token.job.epoch != state.epoch) {
                erase_trace(id);
                return;
            }
            const auto& dec = std::get<Decoded>(backend->payload());
            auto& trace = trace_for(id);
            trace.epoch = state.epoch;
            trace.metrics.present |= OD_METRIC_LLM_PREFILL | OD_METRIC_LLM_DECODE | OD_METRIC_PENDING;
            trace.metrics.ms_llm_prefill = dec.ms_llm_prefill;
            trace.metrics.ms_llm_decode = dec.ms_llm_decode;
            trace.metrics.pending_units = static_cast<int32_t>(state.admitted - state.committed);
            const auto wall = elapsed_ms(trace.started_at);
            decision_times.push_back(wall);
            if (completion.decision == Decision::Listen) record_unit_wall(trace.metrics, wall);
            auto& decision = emit(OD_DECISION, state.epoch, id);
            switch (completion.decision) {
                case Decision::Listen: decision.value.decision = OD_LISTEN; ++summary.listen_units; break;
                case Decision::Speak: decision.value.decision = OD_SPEAK; ++summary.speak_units; break;
                case Decision::ListenWithTail:
                    decision.value.decision = OD_LISTEN_WITH_TAIL; ++summary.listen_with_tail_units; break;
            }
            decision.text = dec.text;
            kv_payload(decision.value, kv);
            decision.value.has_metrics = 1;
            decision.value.metrics = trace.metrics;
            vision_speaking(completion.decision != Decision::Listen || backend->open_turn());
            if (completion.decision == Decision::Listen) erase_trace(id);
            return;
        }
        if (stage == Stage::TTS) {
            if (state.life != Life::Active || completion.token.job.epoch != state.epoch) return;
            const auto& tok = std::get<Tokens>(backend->payload());
            auto& trace = trace_for(id);
            trace.epoch = state.epoch;
            trace.metrics.present |= OD_METRIC_TTS;
            trace.metrics.ms_tts = tok.ms_tts;
            return;
        }
        if (stage == Stage::T2W) {
            if (state.life != Life::Active || completion.token.job.epoch != state.epoch) return;
            const auto& pcm = std::get<Pcm>(backend->payload());
            auto& trace = trace_for(id);
            if (pcm.ms_t2w_mel) {
                trace.metrics.present |= OD_METRIC_T2W_MEL;
                trace.metrics.ms_t2w_mel = *pcm.ms_t2w_mel;
            }
            if (pcm.ms_t2w_vocoder) {
                trace.metrics.present |= OD_METRIC_T2W_VOCODER;
                trace.metrics.ms_t2w_vocoder = *pcm.ms_t2w_vocoder;
            }
            trace.metrics.present |= OD_METRIC_PENDING;
            trace.metrics.pending_units = static_cast<int32_t>(state.admitted - state.committed);
            record_unit_wall(trace.metrics, elapsed_ms(trace.started_at));
            auto& item = emit(OD_UNIT_METRICS, state.epoch, id);
            item.value.has_metrics = 1;
            item.value.metrics = trace.metrics;
            erase_trace(id);
        }
    }

    od_status admit_unit(uint64_t seq, uint64_t epoch, const od_media_unit& unit) {
        if (credit != std::pair{seq, epoch}) return fail(OD_BLOCKED, "missing or stale input credit");
        const auto admitted_at = Clock::now();
        std::vector<int16_t> pcm;
        if (unit.pcm_frames) pcm.assign(unit.pcm, unit.pcm + unit.pcm_frames);
        std::vector<uint8_t> image;
        if (unit.image_size) image.assign(unit.image_bytes, unit.image_bytes + unit.image_size);
        std::string text;
        if (unit.user_text_size) text.assign(unit.user_text, unit.user_text_size);
        return execute([&] {
            auto& trace = trace_for(seq);
            trace = {.started_at = admitted_at, .epoch = 0, .metrics = {}};
            backend->capture(std::move(pcm), {.force_listen = (unit.flags & OD_FORCE_LISTEN) != 0},
                             std::move(image), unit.max_slice_nums, std::move(text));
            credit.reset();
            apply(ev::AdmitInput{});
            auto update = next_vision();
            update.policy.admit(unit.image_size != 0, backend->vision_loaded());
            pending_vision = update;
            if (!first_admitted_at) first_admitted_at = admitted_at;
            return OD_OK;
        });
    }

    bool grant(const State& state, bool prefetch) {
        if (state.life != Life::Active || finishing || state.admitted != state.committed ||
            state.admitted == std::numeric_limits<Id>::max() - 1) return false;
        if (credit) {
            if (!credit_prefetch || prefetch) return false;
            credit_prefetch = false;
            emit(OD_INPUT_IDLE, credit->second, credit->first);
            return true;
        }
        credit = {state.admitted + 1, state.epoch};
        credit_prefetch = prefetch;
        emit(OD_INPUT_CREDIT, state.epoch, credit->first).value.prefetch = prefetch;
        return true;
    }

    // Advance only when the consumer has taken the last event. In particular,
    // BeginRender and CommitRender remain separate owner transactions.
    bool advance() {
        if (!backend || quarantined) return false;
        flush_vision();
        if (!pending.empty()) return true;
        if (const auto done = backend->poll_completion()) {
            complete(*done);
            return true;
        }
        const auto& state = runtime.state();
        if (state.life == Life::Uninit) return false;
        const auto speech = std::find_if(state.jobs.begin(), state.jobs.end(), [](const Job& job) {
            return job.stage != Stage::Encode;
        });
        if (speech != state.jobs.end()) {
            if (overlap_encode && state.life == Life::Active && speech->stage == Stage::T2W && backend->vocoder_started()) {
                if (runtime.can_apply(ev::StartEncode{})) { apply(ev::StartEncode{}); return true; }
                return grant(state, /*prefetch*/ true);
            }
            return false;
        }

        // Handle pending recovery even if no more input arrives, or the
        // next transition is Suspend/Close rather than another LLM write.
        backend->recover_kv();
        // Finish committing previous PCM before dispatcher submits more work.
        for (std::size_t i = 0; i < state.chunk.size(); ++i) {
            if (state.chunk[i] == ChunkState::Ready) {
                const Id media_id = state.rolling ? state.rolling->ids[i] : static_cast<Id>(i) + 1;
                const ev::PublishAudio pub{media_id};
                if (runtime.can_apply(pub)) { apply(pub); return true; }
            }
        }
        for (Id slot = 1; slot <= runtime.config().num_slots; ++slot) {
            const ev::ReclaimSlot reclaim{slot};
            if (runtime.can_apply(reclaim)) { apply(reclaim); return true; }
        }
        if (runtime.can_apply(ev::BeginRender{})) { apply(ev::BeginRender{}); return true; }
        if (runtime.can_apply(ev::CommitRender{})) { apply(ev::CommitRender{}); return true; }
        if (!state.jobs.empty()) return false;
        if (runtime.can_apply(ev::StartLlm{})) {
            std::optional<KvTelemetry> before_slide;
            const auto kv = backend->prepare_input_kv(&before_slide);
            observe_kv(before_slide);
            observe_kv(kv);
            apply(ev::StartLlm{});
            return true;
        }
        if (runtime.can_apply(ev::StartEncode{})) { apply(ev::StartEncode{}); return true; }
        if (runtime.can_apply(ev::StartTts{})) { apply(ev::StartTts{}); return true; }
        if (runtime.can_apply(ev::StartT2w{})) { apply(ev::StartT2w{}); return true; }
        if (state.life == Life::Draining) {
            apply(ev::CompleteSuspend{});
            const auto kv = backend->kv_status();
            observe_kv(kv);
            kv_payload(emit(OD_SUSPENDED, state.epoch).value, kv);
        } else if (state.life == Life::Suspended && finishing) {
            apply(ev::RequestClose{});
        } else if (state.life == Life::Closing) {
            if (state.stop_reason != StopReason::Fault) observe_kv(backend->kv_status());
            apply(ev::CompleteClose{});
            backend.reset(); // safe reset before terminal event and bundle reuse
            if (state.stop_reason == StopReason::Fault) {
                auto& item = emit(OD_FAULTED, state.epoch);
                item.value.fault = OD_ERROR;
                item.text = failure;
            } else {
                auto& item = emit(OD_CLOSED, state.epoch).value;
                item.admitted = state.admitted;
                item.committed = state.committed;
                item.aborted = aborted;
                close_summary(item);
            }
        } else if (state.life == Life::Active && finishing) {
            if (backend->open_turn()) {
                apply(ev::SealSpeech{});
                const auto tail_id = state.admitted + 1;
                trace_for(tail_id) = {.started_at = Clock::now(), .epoch = state.epoch, .metrics = {}};
                backend->prepare_tail(tail_id);
            } else {
                apply(ev::FinishScenario{});
            }
        } else {
            return grant(state, /*prefetch*/ false);
        }
        return true;
    }

    od_status native_failure(const char* what) noexcept {
        try {
            failure = what;
            const auto& state = runtime.state();
            if (!state.jobs.empty()) quarantined = true;
            if (state.life == Life::Uninit || state.life == Life::Closed || state.life == Life::Failed) {
                return fail(OD_ERROR, what);
            }
            if (state.stop_reason != StopReason::Fault) apply(ev::ReportFault{});
            if (quarantined) {
                apply(ev::Quarantine{});
                auto& item = emit(OD_FAULTED, runtime.state().epoch);
                item.value.fault = OD_QUARANTINED;
                item.text = failure;
            }
        } catch (...) {
            quarantined = true; // cannot establish safe retirement/reuse
        }
        return fail(quarantined ? OD_QUARANTINED : OD_ERROR, what);
    }

    template<class F> od_status execute(F&& fn) noexcept {
        try { return fn(); }
        catch (const std::exception& e) { return native_failure(e.what()); }
        catch (...) { return native_failure("unknown session exception"); }
    }

    od_status command(od_command command) {
        const auto& state = runtime.state();
        if (quarantined) return fail_quarantined();
        const auto reserve = command == OD_FORCE_LISTEN_ON ? 2u : 1u;
        if (pending.size() + reserve > event_capacity) return fail(OD_BLOCKED, "poll pending events before issuing another command");
        const bool active = state.life == Life::Active && !finishing;
        switch (command) {
            case OD_START: {
                if (state.life != Life::Uninit) break;
                apply(ev::InitSystem{});
                const auto kv = backend->kv_status();
                observe_kv(kv);
                kv_payload(emit(OD_SESSION_READY, 1).value, kv);
                if (next_vision().policy.request_suspend(true)) apply(ev::BeginSuspend{});
                return OD_OK;
            }
            case OD_INTERRUPT:
            case OD_FORCE_LISTEN_ON:
            case OD_FORCE_LISTEN_OFF: {
                if (!active) break;
                const bool enabled = command == OD_FORCE_LISTEN_ON;
                const bool cancel = command == OD_INTERRUPT || (enabled && !backend->forcing_listen());
                const auto epoch = state.epoch + (cancel ? 1 : 0);
                if (cancel) {
                    apply(ev::UserInterrupt{});
                    emit(OD_INTERRUPTED, epoch);
                }
                if (command != OD_INTERRUPT) {
                    backend->set_force_listen(enabled);
                    emit(OD_FORCE_LISTEN_CHANGED, epoch).value.force_listen = enabled;
                }
                return OD_OK;
            }
            case OD_SUSPEND:
                if (!active) break;
                apply(ev::BeginSuspend{});
                return OD_OK;
            case OD_RESUME:
                if (state.life != Life::Suspended || finishing) break;
                if (next_vision().policy.request_suspend(true)) return fail(OD_BLOCKED, "cannot resume at critical pressure");
                apply(ev::Resume{});
                kv_payload(emit(OD_RESUMED, state.epoch).value, maintain_kv());
                return OD_OK;
            case OD_FINISH:
            case OD_ABORT:
                if (state.life != Life::Active && state.life != Life::Draining && state.life != Life::Suspended) break;
                finishing = true;
                revoke_credit();
                if (command == OD_ABORT) {
                    aborted = true;
                    apply(ev::RequestClose{});
                }
                return OD_OK;
            default: return fail(OD_INVALID_ARGUMENT, "unknown session command");
        }
        return fail(OD_BLOCKED, "command unavailable in the current session state");
    }
};

extern "C" {
od_bundle_options od_default_bundle_options_v2(void) {
    return {sizeof(od_bundle_options), nullptr, nullptr, 4096, 99, 4, "gpu:0", nullptr, nullptr, 0};
}
od_session_options od_default_session_options_v2(void) {
    return {sizeof(od_session_options), nullptr, nullptr, 3, 0, 0, 1, 1.0f, 26, 0.8f, 0.8f, OD_VISION_AUDIO_ONLY, 3};
}
od_vision_policy od_default_vision_policy(void) {
    constexpr VisionPolicyConfig defaults;
    return {sizeof(od_vision_policy), defaults.auto_throttle_while_speaking, defaults.throttled_stride, defaults.idle_unload_units};
}
od_media_unit od_default_media_unit(void) {
    od_media_unit unit{};
    unit.struct_size = sizeof unit;
    return unit;
}
od_voice_profile od_default_voice_profile(void) {
    return {sizeof(od_voice_profile), nullptr, nullptr, nullptr};
}
BundleOptionsV1 od_default_bundle_options(void) {
    return legacy_defaults<BundleOptionsV1>(od_default_bundle_options_v2());
}
SessionOptionsV1 od_default_session_options(void) {
    return legacy_defaults<SessionOptionsV1>(od_default_session_options_v2());
}
const char* od_last_error(void) { return last_error; }

od_status od_bundle_open(const od_bundle_options* options, od_bundle** out) {
    return protect([&] {
        if (!out) return fail(OD_INVALID_ARGUMENT, "null bundle output");
        *out = nullptr;
        const auto opts = copy_options<bundle_v1_size>(options, od_default_bundle_options_v2());
        if (!opts.model_path || !opts.reference_audio_path || !opts.token2wav_device) {
            return fail(OD_INVALID_ARGUMENT, "model_path, reference_audio_path, and token2wav_device are required");
        }
        if (opts.n_ctx <= 0 || opts.n_threads <= 0 || opts.n_gpu_layers < 0 ||
            (opts.enable_vision != 0 && opts.enable_vision != 1)) {
            return fail(OD_INVALID_ARGUMENT, "invalid n_ctx, n_threads, n_gpu_layers, or enable_vision");
        }
        const BundleProgress progress{opts.progress_cb, opts.progress_user_data};
        progress.report(BundleProgress::Stage::Validating);
        const auto device = std::string_view(opts.token2wav_device);
        if (device != "gpu:0" && device != "cpu") {
            return fail(OD_INVALID_ARGUMENT, "unsupported token2wav_device (expected \"gpu:0\" or \"cpu\")");
        }
        const std::filesystem::path model(opts.model_path), voice(opts.reference_audio_path);
        if (!model.is_absolute() || !voice.is_absolute()) return fail(OD_INVALID_ARGUMENT, "model and voice paths must be absolute");
        auto config = bundle_files(model, voice, opts.enable_vision != 0);
        config.n_ctx = opts.n_ctx;
        config.gpu_layers = opts.n_gpu_layers;
        config.n_threads = opts.n_threads;
        config.vocoder_device = device;
        *out = new od_bundle(config, progress);
        return OD_OK;
    });
}

od_status od_bundle_destroy(od_bundle* bundle) {
    return owned(bundle, [&] { delete bundle; return OD_OK; });
}

od_status od_bundle_set_voice(od_bundle* bundle, const od_voice_profile* profile, double* out_transition_ms) {
    return owned(bundle, [&] {
        const auto opts = copy_options<sizeof(od_voice_profile)>(profile, od_default_voice_profile());
        const auto absolute = [](const char* path) { return path && std::filesystem::path(path).is_absolute(); };
        if (!absolute(opts.reference_audio_path) ||
            (opts.prompt_cache_path && !absolute(opts.prompt_cache_path)) ||
            (opts.prompt_bundle_dir && !absolute(opts.prompt_bundle_dir)) ||
            (opts.prompt_cache_path && opts.prompt_bundle_dir)) {
            return fail(OD_INVALID_ARGUMENT, "expected absolute voice paths and at most one prompt override");
        }
        const VoiceProfile voice{opts.reference_audio_path, opts.prompt_cache_path ? opts.prompt_cache_path : "",
                                 opts.prompt_bundle_dir ? opts.prompt_bundle_dir : ""};
        double ms;
        try { ms = time_transition([&] { return bundle->weights.set_voice(voice); }); }
        catch (const std::invalid_argument&) { throw; }
        catch (const std::logic_error& error) { return fail(OD_BLOCKED, error.what()); }
        if (out_transition_ms) *out_transition_ms = ms;
        return OD_OK;
    });
}

od_status od_bundle_set_vision(od_bundle* bundle, int32_t enabled, double* out_transition_ms) {
    return owned(bundle, [&] {
        if (enabled != 0 && enabled != 1) return fail(OD_INVALID_ARGUMENT, "enabled must be 0 or 1");
        double ms;
        try { ms = time_transition([&] { return bundle->weights.set_vision_loaded(enabled != 0); }); }
        catch (const std::logic_error& error) { return fail(OD_BLOCKED, error.what()); }
        if (out_transition_ms) *out_transition_ms = ms;
        return OD_OK;
    });
}

od_status od_bundle_vision_loaded(const od_bundle* bundle, int32_t* out_loaded) {
    return owned(bundle, [&] {
        if (!out_loaded) return fail(OD_INVALID_ARGUMENT, "null vision output");
        *out_loaded = bundle->weights.vision_loaded();
        return OD_OK;
    });
}

od_status od_session_create(od_bundle* bundle, const od_session_options* options, od_session** out) {
    return owned(bundle, [&] {
        if (!out) return fail(OD_INVALID_ARGUMENT, "null session output");
        *out = nullptr;
        const auto opts = copy_options<session_v1_size>(options, od_default_session_options_v2());
        if (!opts.session_id || !*opts.session_id || std::string_view(opts.session_id).size() > 64) {
            return fail(OD_INVALID_ARGUMENT, "session_id must be 1..64 bytes");
        }
        if (opts.overlap_encode != 0 && opts.overlap_encode != 1) {
            return fail(OD_INVALID_ARGUMENT, "overlap_encode must be 0 or 1");
        }
        SessionConfig config;
        if (opts.system_prompt) config.system_prompt = opts.system_prompt;
        config.startup_listen = opts.startup_listen;
        config.sliding_window = SlidingWindow{opts.kv_high_water, opts.kv_low_water};
        config.listen_prob_scale = opts.listen_prob_scale;
        config.max_new_speak_tokens_per_chunk = opts.max_new_speak_tokens_per_chunk;
        config.llm_temperature = opts.llm_temperature;
        config.tts_temperature = opts.tts_temperature;
        VisionPolicy policy;
        policy.request(static_cast<VisionTier>(opts.vision_tier), opts.vision_stride);
        try { *out = new od_session(bundle->weights, opts.session_id, config, opts.overlap_encode != 0, policy); }
        catch (const std::invalid_argument&) { throw; }
        catch (const std::logic_error& e) { return fail(OD_BLOCKED, e.what()); }
        return OD_OK;
    });
}

od_status od_session_command(od_session* session, od_command command) {
    return owned(session, [&] { return session->execute([&] { return session->command(command); }); });
}

od_status od_session_set_listen_prob_scale(od_session* session, float scale) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        if (!(scale >= 0 && scale <= max_listen_prob_scale)) return fail(OD_INVALID_ARGUMENT, "invalid listen_prob_scale");
        if (session->runtime.state().life != Life::Active || session->finishing) {
            return fail(OD_BLOCKED, "listen_prob_scale can only be updated while the session is active");
        }
        session->backend->set_listen_prob_scale(scale);
        return OD_OK;
    });
}

od_status od_session_set_vision_tier(od_session* session, od_vision_tier tier, int32_t stride, double* out_transition_ms) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        auto update = session->next_vision();
        update.policy.request(static_cast<VisionTier>(tier), stride);
        return session->execute([&] { return session->change_vision(update, "set_vision_tier", out_transition_ms); });
    });
}

od_status od_session_set_vision_policy(od_session* session, const od_vision_policy* policy) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        const auto opts = copy_options<sizeof(od_vision_policy)>(policy, od_default_vision_policy());
        if (opts.auto_throttle_while_speaking != 0 && opts.auto_throttle_while_speaking != 1) {
            return fail(OD_INVALID_ARGUMENT, "auto_throttle_while_speaking must be 0 or 1");
        }
        auto update = session->next_vision();
        update.policy.configure({opts.auto_throttle_while_speaking != 0, opts.throttled_stride, opts.idle_unload_units});
        return session->execute([&] { return session->change_vision(update, "set_vision_policy"); });
    });
}

od_status od_session_set_pressure(od_session* session, od_pressure_level level, double* out_transition_ms) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        auto update = session->next_vision();
        update.policy.set_pressure(static_cast<PressureLevel>(level));
        return session->execute([&] { return session->change_vision(update, "set_pressure", out_transition_ms); });
    });
}

od_status od_session_vision_state(const od_session* session, int32_t* out_loaded, od_vision_tier* out_tier, int32_t* out_stride) {
    return owned(session, [&] {
        if (!out_loaded || !out_tier || !out_stride) return fail(OD_INVALID_ARGUMENT, "null vision output");
        if (session->quarantined) return session->fail_quarantined();
        if (!session->backend) return fail(OD_BLOCKED, "no live session");
        const auto snapshot = session->vision_snapshot();
        *out_stride = snapshot.effective_stride;
        *out_tier = snapshot.effective_tier;
        *out_loaded = snapshot.loaded;
        return OD_OK;
    });
}

od_status od_session_vision_detail(const od_session* session, int32_t* out_loaded,
                                   od_vision_tier* out_requested_tier, int32_t* out_requested_stride,
                                   od_vision_tier* out_effective_tier, int32_t* out_effective_stride,
                                   od_pressure_level* out_pressure, const char** out_reason) {
    return owned(session, [&] {
        if (!out_loaded || !out_requested_tier || !out_requested_stride || !out_effective_tier || !out_effective_stride ||
            !out_pressure || !out_reason) return fail(OD_INVALID_ARGUMENT, "null vision detail output");
        if (session->quarantined) return session->fail_quarantined();
        if (!session->backend) return fail(OD_BLOCKED, "no live session");
        const auto snapshot = session->vision_snapshot();
        *out_loaded = snapshot.loaded;
        *out_requested_tier = snapshot.requested_tier;
        *out_requested_stride = snapshot.requested_stride;
        *out_effective_tier = snapshot.effective_tier;
        *out_effective_stride = snapshot.effective_stride;
        *out_pressure = snapshot.pressure;
        *out_reason = snapshot.reason;
        return OD_OK;
    });
}

od_status od_session_push(od_session* session, uint64_t seq, uint64_t epoch,
                          const int16_t* pcm, size_t frames, uint32_t flags) {
    return od_session_push_media(session, seq, epoch, pcm, frames, nullptr, 0, flags);
}

od_status od_session_push_media(od_session* session, uint64_t seq, uint64_t epoch,
                                const int16_t* pcm, size_t frames,
                                const uint8_t* image_bytes, size_t image_size, uint32_t flags) {
    if (!pcm || frames != OD_PCM_INPUT_FRAMES) {
        return owned(session, [&] {
            if (session->quarantined) return session->fail_quarantined();
            return fail(OD_INVALID_ARGUMENT, "expected one PCM16 unit");
        });
    }
    const od_media_unit unit{sizeof(od_media_unit), pcm, frames, image_bytes, image_size, 0, nullptr, 0, flags};
    return od_session_push_unit(session, seq, epoch, &unit);
}

od_status od_session_push_unit(od_session* session, uint64_t seq, uint64_t epoch, const od_media_unit* unit) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        if (!unit || unit->struct_size != sizeof(od_media_unit) || (unit->flags & ~OD_FORCE_LISTEN) ||
            unit->max_slice_nums < 0 || unit->max_slice_nums > OD_MAX_VISION_SLICES) {
            return fail(OD_INVALID_ARGUMENT, "invalid media unit struct_size, flags, or max_slice_nums");
        }
        if (unit->pcm_frames && (!unit->pcm || unit->pcm_frames != OD_PCM_INPUT_FRAMES)) {
            return fail(OD_INVALID_ARGUMENT, "expected zero or one PCM16 unit");
        }
        if (unit->image_size > OD_MAX_IMAGE_BYTES || (unit->image_size && !unit->image_bytes)) {
            return fail(OD_INVALID_ARGUMENT, "expected at most 4 MiB of image bytes");
        }
        if (unit->user_text_size > OD_MAX_TEXT_BYTES || (unit->user_text_size &&
            (!unit->user_text || !valid_user_text({unit->user_text, unit->user_text_size})))) {
            return fail(OD_INVALID_ARGUMENT, "expected at most 8192 bytes of UTF-8 user text without NUL");
        }
        if (!unit->pcm_frames && !unit->user_text_size) {
            if (!unit->image_size) return fail(OD_INVALID_ARGUMENT, "empty media unit");
            if (!session->vision.detail().effective_stride) {
                return fail(OD_BLOCKED, "image-only unit requires active vision");
            }
        }
        return session->admit_unit(seq, epoch, *unit);
    });
}

od_status od_session_ack_playback(od_session* session, uint64_t seq, uint64_t epoch, uint64_t frames) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        const auto life = session->runtime.state().life;
        if (life != Life::Active && life != Life::Draining && life != Life::Suspended) {
            return fail(OD_BLOCKED, "playback acknowledgement unavailable in the current session state");
        }
        if (!session->backend->ack_playback(seq, epoch, frames)) {
            return fail(OD_INVALID_ARGUMENT, "invalid playback identity, frame count, or gap in playback acknowledgements");
        }
        return OD_OK;
    });
}

od_status od_session_set_wake_fd(od_session* session, int fd) {
    return owned(session, [&] {
        session->wake_fd.store(fd, std::memory_order_release);
        return OD_OK;
    });
}

od_status od_session_poll(od_session* session, od_event* out) {
    return owned(session, [&] {
        if (!out) return fail(OD_INVALID_ARGUMENT, "null event output");
        while (session->pending.empty() && !session->quarantined) {
            bool progressed = false;
            const auto status = session->execute([&] {
                progressed = session->advance();
                return OD_OK;
            });
            if (status != OD_OK && session->pending.empty()) return status;
            if (!progressed) break;
        }
        if (session->pending.empty()) {
            return session->quarantined ? session->fail_quarantined() : OD_AGAIN;
        }
        if (session->pending.front().value.kind == OD_INTERRUPTED && !session->quarantined) {
            const auto& state = session->runtime.state();
            // Acknowledge the epoch immediately if a worker has not retired.
            // That event deliberately carries no pre-recovery KV snapshot.
            if (state.jobs.empty() && state.epoch == session->pending.front().value.epoch && state.life == Life::Active) {
                const auto status = session->execute([&] {
                    session->backend->recover_kv();
                    const auto kv = session->backend->kv_status();
                    session->observe_kv(kv);
                    kv_payload(session->pending.front().value, kv);
                    return OD_OK;
                });
                if (status != OD_OK) return status;
            }
        }
        session->delivered = std::move(session->pending.front());
        session->pending.pop_front();
        const auto& item = session->delivered;
        *out = item.value;
        out->session_id = session->id.c_str();
        if (out->kind == OD_DECISION || out->kind == OD_FAULTED || out->kind == OD_VISION_STATE) {
            out->text = item.text.c_str();
            out->text_size = item.text.size();
        }
        if (out->kind == OD_AUDIO_PCM) {
            out->pcm = item.pcm.data();
            out->frames = item.pcm.size();
            session->backend->pcm_delivered(out->unit_seq, out->epoch, out->frames);
            auto& summary = session->summary;
            if (session->first_admitted_at && !(summary.present & OD_SUMMARY_FIRST_PCM_MS)) {
                summary.first_pcm_ms = elapsed_ms(*session->first_admitted_at);
                summary.present |= OD_SUMMARY_FIRST_PCM_MS;
            }
        }
        return OD_OK;
    });
}

od_status od_session_destroy(od_session* session) {
    return owned(session, [&] {
        if (session->quarantined) return session->fail_quarantined();
        if (session->backend && session->runtime.state().life != Life::Uninit) {
            return fail(OD_BLOCKED, "finish or abort and drain the session before destroy");
        }
        delete session;
        return OD_OK;
    });
}
} // extern "C"
