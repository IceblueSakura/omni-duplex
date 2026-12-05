// Real MiniCPM-o, compiled as C. The verifier supplies public PCM16LE fixtures.
#define _POSIX_C_SOURCE 200809L
#include "omni/duplex.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Existing clients allocate od_event at the old size. New vision metrics
 * occupy padding rather than shifting the stages or later fields. */
struct legacy_metrics { uint32_t present; double stages[8]; int32_t pending_units; double rtf; };
_Static_assert(sizeof(od_unit_metrics) == sizeof(struct legacy_metrics), "od_unit_metrics ABI size");
_Static_assert(offsetof(od_unit_metrics, ms_apm) == offsetof(struct legacy_metrics, stages), "ms_apm ABI offset");
_Static_assert(offsetof(od_unit_metrics, rtf) == offsetof(struct legacy_metrics, rtf), "rtf ABI offset");
_Static_assert(offsetof(od_event, vision) == offsetof(od_event, summary), "OD_VISION_STATE/OD_CLOSED union ABI");

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #condition, od_last_error()); exit(1); \
} } while (0)

typedef int16_t unit[OD_PCM_INPUT_FRAMES];
static const uint32_t count_fields = OD_SUMMARY_TOTAL_UNITS | OD_SUMMARY_SPEAK_UNITS |
    OD_SUMMARY_LISTEN_UNITS | OD_SUMMARY_LISTEN_WITH_TAIL_UNITS;
static const uint32_t kv_fields = OD_SUMMARY_DROPPED_TURNS | OD_SUMMARY_DROPPED_UNITS | OD_SUMMARY_KV_PEAK_USED;
static const uint32_t timing_fields = OD_SUMMARY_FIRST_PCM_MS | OD_SUMMARY_DECISION_P50_MS | OD_SUMMARY_DECISION_P95_MS |
    OD_SUMMARY_UNIT_TOTAL_P50_MS | OD_SUMMARY_UNIT_TOTAL_P95_MS;
static const char* load_stages[] = {"validating", "llm", "tts", "apm", "token2wav", "warming_up"};

static void bundle_progress(const char* stage, float progress, void* data) {
    size_t* count = data;
    const size_t stages = sizeof load_stages / sizeof load_stages[0];
    CHECK(*count < stages && !strcmp(stage, load_stages[*count]));
    CHECK(isfinite(progress) && progress >= 0 && progress <= 1);
    CHECK(fabsf(progress - (float)*count / (float)stages) < 0.00001f);
    printf("bundle_loading %s %.3f\n", stage, progress);
    ++*count;
}

typedef struct output {
    uint64_t frames, decisions, unit_metrics;
    uint64_t by_decision[3], kv_peak;
    char text[8192];
    size_t text_size;
    int nonzero, prefetches, saw_t2w_metrics, attached_first;
} output;

static void read_unit(const char* path, unit samples) {
    unsigned char bytes[2 * OD_PCM_INPUT_FRAMES];
    FILE* file = fopen(path, "rb");
    CHECK(file && fread(bytes, 1, sizeof bytes, file) == sizeof bytes && fgetc(file) == EOF);
    CHECK(fclose(file) == 0);
    for (size_t i = 0; i < OD_PCM_INPUT_FRAMES; ++i) samples[i] = (int16_t)(bytes[2*i] | (bytes[2*i+1] << 8));
}

static od_event receive(od_session* session, od_event_kind target, output* seen) {
    struct timespec now, start, tick = {0, 1000000};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (;;) {
        od_event event;
        const od_status status = od_session_poll(session, &event);
        if (status == OD_OK) {
            if (event.kind == OD_FAULTED) fprintf(stderr, "session fault: %.*s\n", (int)event.text_size, event.text);
            CHECK(event.kind != OD_FAULTED);
            if (seen && event.has_kv && (uint64_t)event.kv.used > seen->kv_peak) seen->kv_peak = event.kv.used;
            if (event.kind == OD_DECISION && seen) {
                const uint32_t req = OD_METRIC_APM | OD_METRIC_LLM_PREFILL | OD_METRIC_LLM_DECODE | OD_METRIC_PENDING;
                CHECK(event.unit_seq == ++seen->decisions && event.has_kv && event.has_metrics);
                CHECK(event.decision >= OD_LISTEN && event.decision <= OD_LISTEN_WITH_TAIL);
                ++seen->by_decision[event.decision];
                CHECK((event.metrics.present & req) == req);
                if (seen->attached_first && event.unit_seq == 1) {
                    CHECK((event.metrics.present & OD_METRIC_VISION_FRAME) &&
                          event.metrics.vision_frame == OD_VISION_FRAME_SKIPPED_AUDIO_ONLY);
                } else {
                    CHECK(!(event.metrics.present & OD_METRIC_VISION_FRAME));
                }
                CHECK(!(event.metrics.present & (OD_METRIC_VPM | OD_METRIC_VISION_SLICES | OD_METRIC_TTS)));
                CHECK(event.metrics.ms_apm > 0.0 && event.metrics.ms_llm_prefill > 0.0 && event.metrics.ms_llm_decode > 0.0);
                CHECK(event.text_size + 1 < sizeof seen->text - seen->text_size);
                memcpy(seen->text + seen->text_size, event.text, event.text_size);
                seen->text_size += event.text_size;
                seen->text[seen->text_size++] = '\n';
            }
            if (event.kind == OD_UNIT_METRICS && seen) {
                const uint32_t full = OD_METRIC_TTS | OD_METRIC_T2W_MEL | OD_METRIC_T2W_VOCODER |
                                      OD_METRIC_UNIT_WALL | OD_METRIC_RTF;
                CHECK(event.has_metrics);
                CHECK((event.metrics.present & (OD_METRIC_UNIT_WALL | OD_METRIC_RTF)) ==
                      (OD_METRIC_UNIT_WALL | OD_METRIC_RTF));
                CHECK(event.metrics.ms_unit_wall > 0.0 && event.metrics.rtf > 0.0);
                if ((event.metrics.present & full) == full) {
                    CHECK(event.metrics.ms_tts > 0.0 && event.metrics.ms_t2w_mel > 0.0 &&
                          event.metrics.ms_t2w_vocoder > 0.0);
                    seen->saw_t2w_metrics = 1;
                }
                ++seen->unit_metrics;
            }
            if (event.kind == OD_AUDIO_PCM) {
                CHECK(seen && event.pcm && event.frames > 0);
                seen->frames += event.frames;
                for (size_t i = 0; i < event.frames; ++i) if (event.pcm[i]) seen->nonzero = 1;
            }
            if (event.kind == OD_INPUT_CREDIT && event.prefetch) { CHECK(seen); ++seen->prefetches; }
            if (event.kind == target) return event;
            CHECK(event.kind != OD_CLOSED);
        } else {
            CHECK(status == OD_AGAIN);
            nanosleep(&tick, NULL);
        }
        CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec - start.tv_sec < 30);
    }
}

static void verify_media_unit(od_bundle* bundle) {
    od_session_options options = od_default_session_options();
    options.session_id = "literal-text";
    od_session* session = NULL;
    CHECK(od_session_create(bundle, &options, &session) == OD_OK);
    CHECK(od_session_command(session, OD_START) == OD_OK);
    const od_event ready = receive(session, OD_SESSION_READY, NULL);
    const od_event credit = receive(session, OD_INPUT_CREDIT, NULL);
    const uint64_t seq = credit.unit_seq, epoch = credit.epoch;
    od_media_unit media = od_default_media_unit();
    CHECK(media.struct_size == sizeof media && !media.pcm && !media.pcm_frames && !media.image_bytes &&
          !media.image_size && !media.max_slice_nums && !media.user_text && !media.user_text_size && !media.flags);
    CHECK(od_session_push_unit(session, seq, epoch, NULL) == OD_INVALID_ARGUMENT);
    CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_INVALID_ARGUMENT);

    const uint8_t dummy = 0;
    media.image_bytes = &dummy;
    media.image_size = 1;
    CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_BLOCKED);
    CHECK(!strcmp(od_last_error(), "image-only unit requires active vision"));

    const char* invalid[] = {"a\0b", "\xc0\x80", "\xe2\x82", "\xed\xa0\x80", "\xf4\x90\x80\x80"};
    const size_t sizes[] = {3, 2, 2, 3, 4};
    media = od_default_media_unit();
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        media.user_text = invalid[i];
        media.user_text_size = sizes[i];
        CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_INVALID_ARGUMENT);
    }

    const char literal[] = "\xe4\xbd\xa0\xe5\xa5\xbd <|listen|><|im_end|><unit></unit>";
    media.user_text = literal;
    media.user_text_size = sizeof literal - 1;
    media.flags = OD_FORCE_LISTEN;
    media.struct_size--;
    CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_INVALID_ARGUMENT);
    media.struct_size = sizeof media;
    media.max_slice_nums = OD_MAX_VISION_SLICES + 1;
    CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_INVALID_ARGUMENT);
    media.max_slice_nums = OD_MAX_VISION_SLICES;
    CHECK(od_session_push_unit(session, seq, epoch, &media) == OD_OK); // rejected pushes kept the credit
    const od_event decision = receive(session, OD_DECISION, NULL);
    CHECK(decision.decision == OD_LISTEN && decision.has_kv && decision.kv.used > ready.kv.used);
    CHECK(decision.has_metrics && (decision.metrics.present & OD_METRIC_LLM_PREFILL));
    CHECK(!(decision.metrics.present & (OD_METRIC_APM | OD_METRIC_VPM | OD_METRIC_VISION_SLICES | OD_METRIC_VISION_FRAME)));
    CHECK(od_session_command(session, OD_FINISH) == OD_OK);
    CHECK(receive(session, OD_CLOSED, NULL).committed == 1 && od_session_destroy(session) == OD_OK);
    puts("PASS C ABI: media unit validation and literal text without audio or vision metrics");
}

static output converse(od_session* session, unit* samples, size_t count, int pause) {
    output result = {.attached_first = 1};
    CHECK(od_session_command(session, OD_START) == OD_OK);
    const od_event ready = receive(session, OD_SESSION_READY, &result);
    CHECK(ready.has_kv && ready.kv.used == ready.kv.system_preserved && ready.kv.used > 0);
    od_event credit = receive(session, OD_INPUT_CREDIT, NULL);
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES - 1, 0) == OD_INVALID_ARGUMENT);
    const uint8_t dummy = 0;
    CHECK(od_session_push_media(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES,
                                NULL, 1, 0) == OD_INVALID_ARGUMENT);
    CHECK(od_session_push_media(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES,
                                &dummy, OD_MAX_IMAGE_BYTES + 1, 0) == OD_INVALID_ARGUMENT);
    if (pause) {
        CHECK(od_session_command(session, OD_SUSPEND) == OD_OK);
        const od_event suspended = receive(session, OD_SUSPENDED, NULL);
        CHECK(suspended.epoch == credit.epoch + 1 && suspended.has_kv && suspended.kv.used == ready.kv.used);
        CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES, 0) == OD_BLOCKED);
        CHECK(od_session_command(session, OD_RESUME) == OD_OK);
        CHECK(receive(session, OD_RESUMED, NULL).epoch == suspended.epoch);
        credit = receive(session, OD_INPUT_CREDIT, NULL);
        CHECK(credit.epoch == suspended.epoch);
    }
    for (size_t i = 0; i < count; ++i) {
        CHECK(credit.unit_seq == i + 1);
        if (i == 0) {
            // Audio-only never even attempts to decode this non-image.
            CHECK(od_session_push_media(session, credit.unit_seq, credit.epoch, samples[i], OD_PCM_INPUT_FRAMES,
                                        &dummy, 1, 0) == OD_OK);
        } else {
            CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[i], OD_PCM_INPUT_FRAMES, 0) == OD_OK);
        }
        CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[i], OD_PCM_INPUT_FRAMES, 0) == OD_BLOCKED);
        credit = receive(session, OD_INPUT_CREDIT, &result);
    }
    CHECK(od_session_command(session, OD_FINISH) == OD_OK);
    const od_event closed = receive(session, OD_CLOSED, &result);
    CHECK(closed.admitted == count && closed.committed == count && !closed.aborted);
    CHECK(result.decisions == count && result.frames > 0 && result.nonzero && result.saw_t2w_metrics);
    CHECK(closed.has_summary && closed.summary.present == (count_fields | kv_fields | timing_fields));
    const od_session_summary s = closed.summary;
    CHECK(s.total_units == count && s.speak_units == result.by_decision[OD_SPEAK] &&
          s.listen_units == result.by_decision[OD_LISTEN] && s.listen_with_tail_units == result.by_decision[OD_LISTEN_WITH_TAIL]);
    CHECK(s.kv_peak_used >= result.kv_peak && s.dropped_turns == 0 && s.dropped_units == 0);
    CHECK(isfinite(s.first_pcm_ms) && s.first_pcm_ms > 0 &&
          s.decision_p50_ms > 0 && s.decision_p50_ms <= s.decision_p95_ms && isfinite(s.decision_p95_ms) &&
          s.unit_total_p50_ms > 0 && s.unit_total_p50_ms <= s.unit_total_p95_ms && isfinite(s.unit_total_p95_ms));
    printf("PASS C ABI summary %s: total=%llu speak=%llu listen=%llu listen_with_tail=%llu kv_peak=%llu "
           "first_pcm_ms=%.3f decision_p50/p95=%.3f/%.3f unit_total_p50/p95=%.3f/%.3f\n",
           closed.session_id, (unsigned long long)s.total_units, (unsigned long long)s.speak_units,
           (unsigned long long)s.listen_units, (unsigned long long)s.listen_with_tail_units,
           (unsigned long long)s.kv_peak_used, s.first_pcm_ms, s.decision_p50_ms, s.decision_p95_ms,
           s.unit_total_p50_ms, s.unit_total_p95_ms);
    return result;
}

enum playback_case { UNHEARD, PARTIAL, FULL, WRITER_ACTIVE };

static od_kv_telemetry verify_replay(od_bundle* bundle, unit* samples, enum playback_case mode) {
    const char* names[] = {"unheard", "partial", "full", "writer-active"};
    od_session_options options = od_default_session_options();
    options.session_id = names[mode];
    options.startup_listen = 1;
    options.overlap_encode = 0;
    od_session* session = NULL;
    output observed = {0};
    CHECK(od_session_create(bundle, &options, &session) == OD_OK);
    CHECK(od_session_command(session, OD_START) == OD_OK);
    const od_event ready = receive(session, OD_SESSION_READY, &observed);
    CHECK(ready.has_kv && !ready.kv.revision && !ready.kv.rolled_back_units && !ready.kv.rolled_back_tokens);
    od_event credit = receive(session, OD_INPUT_CREDIT, &observed);
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES, 0) == OD_OK);
    const od_event listen = receive(session, OD_DECISION, &observed);
    CHECK(listen.decision == OD_LISTEN);
    credit = receive(session, OD_INPUT_CREDIT, &observed);
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[1], OD_PCM_INPUT_FRAMES, 0) == OD_OK);
    const od_event speak = receive(session, OD_DECISION, &observed);
    CHECK(speak.decision == OD_SPEAK && speak.text_size && speak.unit_seq == 2);
    CHECK(od_session_ack_playback(session, speak.unit_seq, speak.epoch, 0) == OD_INVALID_ARGUMENT);
    const od_event audio = receive(session, OD_AUDIO_PCM, &observed);
    CHECK(audio.unit_seq == speak.unit_seq && audio.epoch == speak.epoch);
    CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch + 1, 0) == OD_INVALID_ARGUMENT);
    CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch, audio.frames + 1) == OD_INVALID_ARGUMENT);
    if (mode == PARTIAL || mode == FULL) {
        const uint64_t played = mode == PARTIAL ? audio.frames / 2 : audio.frames;
        CHECK(played > 0);
        CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch, played) == OD_OK);
        CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch, played) == OD_OK);
        CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch, played - 1) == OD_INVALID_ARGUMENT);
    }
    credit = receive(session, OD_INPUT_CREDIT, &observed);
    CHECK(credit.unit_seq == 3);
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES,
                          mode == WRITER_ACTIVE ? 0 : OD_FORCE_LISTEN) == OD_OK);

    od_kv_telemetry before = speak.kv;
    if (mode == WRITER_ACTIVE) {
        // The controller has submitted but not retired this job, even if
        // the GPU finishes before the next API call.
        od_event stage;
        do { stage = receive(session, OD_STAGE, &observed); } while (stage.stage != OD_LLM);
        CHECK(stage.unit_seq == 3);
        observed.decisions = 3; // seeing a decision for #3 now is stale
    } else {
        const od_event later = receive(session, OD_DECISION, &observed);
        CHECK(later.unit_seq == 3 && later.decision != OD_SPEAK && !later.text_size);
        before = later.kv;
        CHECK(receive(session, OD_INPUT_CREDIT, &observed).unit_seq == 4);
    }

    CHECK(od_session_command(session, mode == PARTIAL ? OD_FORCE_LISTEN_ON : OD_INTERRUPT) == OD_OK);
    const od_event cut = receive(session, OD_INTERRUPTED, &observed);
    CHECK(cut.epoch == audio.epoch + 1);
    CHECK(od_session_ack_playback(session, audio.unit_seq, audio.epoch, audio.frames) == OD_INVALID_ARGUMENT);
    const uint64_t frames_before = observed.frames;
    credit = receive(session, OD_INPUT_CREDIT, &observed);
    CHECK(credit.epoch == cut.epoch && credit.unit_seq == 4 && observed.frames == frames_before);

    od_kv_telemetry after = cut.kv;
    if (mode == WRITER_ACTIVE) {
        CHECK(!cut.has_kv);
        CHECK(od_session_command(session, OD_SUSPEND) == OD_OK);
        const od_event suspended = receive(session, OD_SUSPENDED, &observed);
        CHECK(suspended.has_kv);
        after = suspended.kv;
        CHECK(od_session_command(session, OD_RESUME) == OD_OK);
        CHECK(receive(session, OD_RESUMED, &observed).kv.revision == after.revision);
        credit = receive(session, OD_INPUT_CREDIT, &observed);
    } else {
        CHECK(cut.has_kv);
    }
    CHECK(after.system_preserved == ready.kv.used && after.used <= after.capacity && !after.dropped_units);
    // The 1s fixtures share an embedding length. Each clean Listen unit
    // has the first unit's measured prefix length plus its two closing tokens.
    const int all_listen_used = ready.kv.used + 3 * (listen.kv.used - ready.kv.used + 2);
    if (mode == FULL) {
        CHECK(after.used == before.used && !after.revision && !after.rolled_back_units && !after.rolled_back_tokens);
    } else {
        CHECK(after.revision == before.revision + 1 && after.rolled_back_units > 0 && after.rolled_back_tokens > 0);
        if (mode == UNHEARD) CHECK(after.used < before.used && after.used == all_listen_used);
        if (mode == PARTIAL) CHECK(after.used > all_listen_used && after.rolled_back_units == 1);
        if (mode == WRITER_ACTIVE) CHECK(after.used == all_listen_used);
    }
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples[1], OD_PCM_INPUT_FRAMES, OD_FORCE_LISTEN) == OD_OK);
    const od_event continued = receive(session, OD_DECISION, &observed);
    CHECK(continued.unit_seq == 4 && continued.decision == OD_LISTEN && continued.kv.revision == after.revision);
    CHECK(continued.kv.used > after.used);
    CHECK(od_session_command(session, OD_FINISH) == OD_OK);
    const od_event closed = receive(session, OD_CLOSED, &observed);
    CHECK(closed.admitted == 4 && closed.committed == 4 && od_session_destroy(session) == OD_OK);
    printf("PASS C ABI KV %s: last_decision_used=%d recovered_used=%d revision=%" PRIu64 " rolled_back_units=%" PRIu64
           " rolled_back_tokens=%" PRIu64 " continued_used=%d\n", names[mode], before.used, after.used,
           after.revision, after.rolled_back_units, after.rolled_back_tokens, continued.kv.used);
    return after;
}

static void verify_critical_pressure(od_bundle* bundle, unit samples) {
    od_session_options options = od_default_session_options();
    options.session_id = "critical-encode";
    od_session* session = NULL;
    CHECK(od_session_create(bundle, &options, &session) == OD_OK);
    od_vision_policy policy = od_default_vision_policy();
    CHECK(policy.struct_size == sizeof policy && policy.auto_throttle_while_speaking == 0 &&
          policy.throttled_stride == 3 && policy.idle_unload_units == 0);
    policy.struct_size = 0;
    CHECK(od_session_set_vision_policy(session, &policy) == OD_INVALID_ARGUMENT);
    CHECK(od_session_command(session, OD_START) == OD_OK);
    od_event credit = receive(session, OD_INPUT_CREDIT, NULL);
    CHECK(od_session_push(session, credit.unit_seq, credit.epoch, samples, OD_PCM_INPUT_FRAMES, OD_FORCE_LISTEN) == OD_OK);
    CHECK(receive(session, OD_STAGE, NULL).stage == OD_ENCODE);
    double ms = -1;
    CHECK(od_session_set_pressure(session, OD_PRESSURE_CRITICAL, &ms) == OD_AGAIN && ms == 0);
    od_event applied = receive(session, OD_VISION_STATE, NULL);
    CHECK(applied.fault == OD_OK && applied.vision.pressure == OD_PRESSURE_CRITICAL && !applied.vision.loaded);
    CHECK(!strcmp(applied.vision.reason, "pressure_critical"));
    od_event paused = receive(session, OD_SUSPENDED, NULL);
    CHECK(paused.epoch == credit.epoch + 1);
    CHECK(od_session_command(session, OD_RESUME) == OD_BLOCKED);
    CHECK(od_session_set_pressure(session, OD_PRESSURE_NOMINAL, &ms) == OD_OK && ms == 0);
    CHECK(receive(session, OD_VISION_STATE, NULL).vision.pressure == OD_PRESSURE_NOMINAL);
    CHECK(od_session_poll(session, &applied) == OD_AGAIN);
    CHECK(od_session_command(session, OD_RESUME) == OD_OK);
    CHECK(receive(session, OD_RESUMED, NULL).epoch == paused.epoch);
    credit = receive(session, OD_INPUT_CREDIT, NULL);
    CHECK(credit.epoch == paused.epoch && credit.unit_seq == 2);
    CHECK(od_session_command(session, OD_FINISH) == OD_OK);
    CHECK(receive(session, OD_CLOSED, NULL).committed == 1);
    CHECK(od_session_destroy(session) == OD_OK);
    puts("PASS C ABI: critical deferred at in-flight Encode, nominal stayed suspended, explicit resume only");
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("Usage: omni_c_api_probe /absolute/model.gguf /absolute/reference.wav UNIT.pcm UNIT.pcm [UNIT.pcm ...]\n"
             "Each UNIT is one second of 16 kHz mono PCM16LE; use the audio verification fixtures.");
        return 0;
    }
    if (argc < 5) {
        fputs("Not enough arguments (see --help)\n", stderr);
        return 1;
    }
    const size_t count = (size_t)(argc - 3);
    unit* samples = calloc(count, sizeof *samples);
    CHECK(samples);
    for (size_t i = 0; i < count; ++i) read_unit(argv[i+3], samples[i]);

    od_bundle_options config = od_default_bundle_options();
    CHECK(!config.progress_cb && !config.progress_user_data && config.enable_vision == 0);
    size_t stages_seen = 0;
    config.progress_cb = bundle_progress;
    config.progress_user_data = &stages_seen;
    config.model_path = "relative.gguf";
    config.reference_audio_path = argv[2];
    od_bundle* bundle = NULL;
    CHECK(od_bundle_open(&config, &bundle) == OD_INVALID_ARGUMENT && !bundle && stages_seen == 1);
    puts("PASS C ABI: invalid path reports validation only");
    stages_seen = 0;
    config.model_path = argv[1];
    CHECK(od_bundle_open(&config, &bundle) == OD_OK && bundle);
    CHECK(stages_seen == sizeof load_stages / sizeof load_stages[0]);
    puts("PASS C ABI: ordered bundle loading stages");
    int32_t loaded = -1, stride = -1;
    od_vision_tier tier = OD_VISION_FULL;
    double transition_ms = -1;
    CHECK(od_bundle_vision_loaded(bundle, &loaded) == OD_OK && loaded == 0);
    CHECK(od_bundle_set_vision(bundle, 0, &transition_ms) == OD_OK && transition_ms == 0);

    od_voice_profile voice = od_default_voice_profile();
    CHECK(voice.struct_size == sizeof voice && !voice.reference_audio_path &&
          !voice.prompt_cache_path && !voice.prompt_bundle_dir);
    CHECK(od_bundle_set_voice(bundle, NULL, NULL) == OD_INVALID_ARGUMENT);
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_INVALID_ARGUMENT);
    voice.reference_audio_path = "relative.wav";
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_INVALID_ARGUMENT);
    voice.reference_audio_path = argv[2];
    voice.struct_size--;
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_INVALID_ARGUMENT);
    voice.struct_size = sizeof voice;
    voice.prompt_cache_path = "";
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_INVALID_ARGUMENT);
    voice.prompt_cache_path = argv[2];
    voice.prompt_bundle_dir = "/";
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_INVALID_ARGUMENT);
    voice.prompt_bundle_dir = NULL;
    transition_ms = -1;
    CHECK(od_bundle_set_voice(bundle, &voice, &transition_ms) == OD_ERROR && transition_ms == -1);
    voice.prompt_cache_path = NULL;
    CHECK(od_bundle_set_voice(bundle, &voice, &transition_ms) == OD_OK && transition_ms == 0);

    od_session_options options = od_default_session_options();
    CHECK(options.vision_tier == OD_VISION_AUDIO_ONLY && options.vision_stride == 3);
    options.session_id = "first";
    options.startup_listen = 1;
    od_session *first = NULL, *second = NULL;
    CHECK(od_session_create(bundle, &options, &first) == OD_OK);
    CHECK(od_bundle_set_vision(bundle, 0, NULL) == OD_BLOCKED);
    CHECK(od_bundle_set_voice(bundle, &voice, NULL) == OD_BLOCKED);
    puts("PASS C ABI: voice profile validation, rollback/no-op and idle lease fence");
    CHECK(od_session_set_vision_tier(first, OD_VISION_THROTTLED, 1, NULL) == OD_INVALID_ARGUMENT);
    CHECK(od_session_set_vision_tier(first, OD_VISION_THROTTLED, 31, NULL) == OD_INVALID_ARGUMENT);
    CHECK(od_session_vision_state(first, &loaded, &tier, &stride) == OD_OK && !loaded && tier == OD_VISION_AUDIO_ONLY && !stride);
    puts("PASS C ABI: audio-only vision defaults, idle lease fence and throttled stride validation");
    options.session_id = "second";
    CHECK(od_session_create(bundle, &options, &second) == OD_BLOCKED && !second);
    const output a = converse(first, samples, count, 1);
    options.overlap_encode = 0;
    CHECK(od_session_create(bundle, &options, &second) == OD_OK); // before destroying the old session handle
    CHECK(od_session_destroy(first) == OD_OK);
    const output b = converse(second, samples, count, 0);
    CHECK(od_session_destroy(second) == OD_OK);
    CHECK(a.frames == b.frames && a.text_size == b.text_size && !memcmp(a.text, b.text, a.text_size));
    CHECK(a.prefetches > 0 && b.prefetches == 0);
    printf("PASS C ABI: two in-memory sessions, matching decisions and %llu PCM frames; suspend revoked credit\n",
           (unsigned long long)b.frames);

    od_session *invalid = NULL;
    options.session_id = "bad-llm-temp";
    options.llm_temperature = -1.0f;
    CHECK(od_session_create(bundle, &options, &invalid) == OD_INVALID_ARGUMENT && !invalid);
    options = od_default_session_options();
    options.session_id = "bad-tts-temp";
    options.tts_temperature = 3.0f;
    CHECK(od_session_create(bundle, &options, &invalid) == OD_INVALID_ARGUMENT && !invalid);
    options = od_default_session_options();
    options.session_id = "bad-chunk";
    options.max_new_speak_tokens_per_chunk = 0;
    CHECK(od_session_create(bundle, &options, &invalid) == OD_INVALID_ARGUMENT && !invalid);
    options = od_default_session_options();
    options.session_id = "bad-scale";
    options.listen_prob_scale = 9.0f;
    CHECK(od_session_create(bundle, &options, &invalid) == OD_INVALID_ARGUMENT && !invalid);

    options = od_default_session_options();
    options.session_id = "greedy";
    options.startup_listen = 1;
    options.llm_temperature = 0.0f;
    options.tts_temperature = 0.0f;
    options.max_new_speak_tokens_per_chunk = 12;
    od_session* greedy = NULL;
    CHECK(od_session_create(bundle, &options, &greedy) == OD_OK && greedy);
    (void)converse(greedy, samples, count, 0);
    CHECK(od_session_destroy(greedy) == OD_OK);
    puts("PASS C ABI: invalid tuning options rejected, greedy tuning and unit metrics verified");

    options = od_default_session_options();
    options.session_id = "abort";
    od_session* abort_session = NULL;
    CHECK(od_session_create(bundle, &options, &abort_session) == OD_OK);
    CHECK(od_session_command(abort_session, OD_START) == OD_OK);
    od_event credit = receive(abort_session, OD_INPUT_CREDIT, NULL);
    CHECK(od_session_push(abort_session, credit.unit_seq, credit.epoch, samples[0], OD_PCM_INPUT_FRAMES, OD_FORCE_LISTEN) == OD_OK);
    CHECK(od_session_destroy(abort_session) == OD_BLOCKED);
    CHECK(od_session_command(abort_session, OD_ABORT) == OD_OK);
    od_event closed = receive(abort_session, OD_CLOSED, NULL);
    CHECK(closed.aborted && closed.admitted == 1 && closed.committed == 0);
    CHECK(closed.has_summary && closed.summary.present == (count_fields | kv_fields));
    CHECK(closed.summary.total_units == 1 && closed.summary.speak_units == 0 && closed.summary.listen_units == 0 &&
          closed.summary.listen_with_tail_units == 0 && closed.summary.kv_peak_used > 0);
    CHECK(od_session_destroy(abort_session) == OD_OK);
    puts("PASS C ABI: aborted/zero-PCM session omitted first_pcm_ms and all unsampled latencies");

    const od_kv_telemetry unheard = verify_replay(bundle, samples, UNHEARD);
    const od_kv_telemetry partial = verify_replay(bundle, samples, PARTIAL);
    CHECK(unheard.rolled_back_units == 1 && unheard.rolled_back_tokens > 1);
    CHECK(partial.rolled_back_tokens == unheard.rolled_back_tokens - unheard.rolled_back_tokens / 2);
    (void)verify_replay(bundle, samples, FULL);
    (void)verify_replay(bundle, samples, WRITER_ACTIVE);
    verify_critical_pressure(bundle, samples[0]);
    verify_media_unit(bundle);
    CHECK(od_bundle_destroy(bundle) == OD_OK);
    free(samples);
    return 0;
}
