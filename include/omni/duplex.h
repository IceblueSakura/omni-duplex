#ifndef OMNI_DUPLEX_H
#define OMNI_DUPLEX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OD_PCM_INPUT_FRAMES 16000
#define OD_PCM_INPUT_HZ 16000
#define OD_PCM_OUTPUT_HZ 24000
#define OD_MAX_IMAGE_BYTES (4u * 1024u * 1024u)
#define OD_MAX_TEXT_BYTES 8192u
#define OD_MAX_VISION_SLICES 9
#define OD_FORCE_LISTEN 1u

typedef struct od_bundle od_bundle;
typedef struct od_session od_session;

typedef enum od_status {
    OD_OK, OD_AGAIN, OD_INVALID_ARGUMENT, OD_BLOCKED, OD_WRONG_THREAD, OD_ERROR, OD_QUARANTINED
} od_status;

/* Synchronous on the opening thread. Progress is the fraction of load stages
 * completed at this stage's entry, not an estimate of bytes or time left.
 * The stage string is borrowed for the duration of the callback. */
typedef void (*od_bundle_progress_cb)(const char* stage, float progress, void* user_data);

typedef struct od_bundle_options {
    size_t struct_size;
    /* Absolute LLM and reference WAV paths; other GGUFs in the standard layout. */
    const char* model_path;
    const char* reference_audio_path;
    int32_t n_ctx;
    int32_t n_gpu_layers;
    int32_t n_threads;
    /* Token2Mel device. The locked macOS backend defaults its vocoder to CPU. */
    const char* token2wav_device;
    od_bundle_progress_cb progress_cb;
    void* progress_user_data;
    int32_t enable_vision; /* 0 (default) or 1 */
} od_bundle_options;

typedef struct od_voice_profile {
    size_t struct_size;
    const char* reference_audio_path; /* required absolute WAV path */
    const char* prompt_cache_path;    /* optional absolute prompt_cache.gguf path; NULL = bundle default */
    const char* prompt_bundle_dir;    /* optional absolute PromptBundle directory; mutually exclusive with prompt_cache_path */
} od_voice_profile;

od_voice_profile od_default_voice_profile(void);

typedef enum od_vision_tier {
    OD_VISION_AUDIO_ONLY = 0, OD_VISION_THROTTLED = 1, OD_VISION_FULL = 2
} od_vision_tier;

typedef enum od_pressure_level {
    OD_PRESSURE_NOMINAL = 0, OD_PRESSURE_FAIR = 1, OD_PRESSURE_SERIOUS = 2, OD_PRESSURE_CRITICAL = 3
} od_pressure_level;

typedef enum od_vision_frame_status {
    OD_VISION_FRAME_NONE = 0, OD_VISION_FRAME_ENCODED = 1,
    OD_VISION_FRAME_SKIPPED_THROTTLED = 2, OD_VISION_FRAME_SKIPPED_AUDIO_ONLY = 3
} od_vision_frame_status;

typedef struct od_vision_policy {
    size_t struct_size;
    int32_t auto_throttle_while_speaking; /* 0 (default) or 1 */
    int32_t throttled_stride;             /* 2..30, default 3 */
    uint32_t idle_unload_units;           /* 0 disables idle unload */
} od_vision_policy;

typedef struct od_session_options {
    size_t struct_size;
    const char* session_id;    /* nonempty, at most 64 bytes */
    const char* system_prompt; /* NULL selects the default */
    int32_t startup_listen;
    int32_t kv_high_water;     /* both zero selects automatic watermarks */
    int32_t kv_low_water;
    int32_t overlap_encode;    /* 0 or 1 (default); at most one prefetched input */
    float listen_prob_scale;                /* [0, 8], default 1.0 */
    int32_t max_new_speak_tokens_per_chunk; /* 1..32, default 26 */
    float llm_temperature;                  /* [0, 2], default 0.8 */
    float tts_temperature;                  /* [0, 2], default 0.8 */
    od_vision_tier vision_tier;              /* default audio-only */
    int32_t vision_stride;                  /* throttled: 2..30, default 3 */
} od_session_options;

typedef enum od_command {
    OD_START, OD_INTERRUPT, OD_SUSPEND, OD_RESUME, OD_FORCE_LISTEN_ON, OD_FORCE_LISTEN_OFF,
    OD_FINISH, OD_ABORT
} od_command;

typedef enum od_event_kind {
    OD_SESSION_READY, OD_INPUT_CREDIT, OD_STAGE, OD_DECISION, OD_AUDIO_PCM,
    OD_INTERRUPTED, OD_SUSPENDED, OD_RESUMED, OD_CLOSED, OD_FAULTED, OD_INPUT_IDLE, OD_FORCE_LISTEN_CHANGED,
    OD_UNIT_METRICS, OD_VISION_STATE
} od_event_kind;

enum od_metric_flags {
    OD_METRIC_APM         = 1u << 0,
    OD_METRIC_VPM         = 1u << 1,
    OD_METRIC_LLM_PREFILL = 1u << 2,
    OD_METRIC_LLM_DECODE  = 1u << 3,
    OD_METRIC_TTS         = 1u << 4,
    OD_METRIC_T2W_MEL     = 1u << 5,
    OD_METRIC_T2W_VOCODER = 1u << 6,
    OD_METRIC_UNIT_WALL   = 1u << 7,
    OD_METRIC_PENDING     = 1u << 8,
    OD_METRIC_RTF         = 1u << 9,
    OD_METRIC_VISION_FRAME = 1u << 10,
    OD_METRIC_VISION_SLICES = 1u << 11
};

typedef struct od_unit_metrics {
    uint32_t present;
    int32_t vision_slices; /* encoded chunk count (overview + tiles); uses ABI padding before ms_apm */
    double ms_apm, ms_vpm, ms_llm_prefill, ms_llm_decode, ms_tts, ms_t2w_mel, ms_t2w_vocoder, ms_unit_wall;
    int32_t pending_units;
    int32_t vision_frame; /* od_vision_frame_status; uses existing ABI padding before rtf */
    double rtf;
} od_unit_metrics;

typedef enum od_summary_flags {
    OD_SUMMARY_TOTAL_UNITS            = 1u << 0,
    OD_SUMMARY_SPEAK_UNITS            = 1u << 1,
    OD_SUMMARY_LISTEN_UNITS           = 1u << 2,
    OD_SUMMARY_LISTEN_WITH_TAIL_UNITS = 1u << 3,
    OD_SUMMARY_DROPPED_TURNS          = 1u << 4,
    OD_SUMMARY_DROPPED_UNITS          = 1u << 5,
    OD_SUMMARY_KV_PEAK_USED           = 1u << 6,
    OD_SUMMARY_FIRST_PCM_MS           = 1u << 7,
    OD_SUMMARY_DECISION_P50_MS        = 1u << 8,
    OD_SUMMARY_DECISION_P95_MS        = 1u << 9,
    OD_SUMMARY_UNIT_TOTAL_P50_MS      = 1u << 10,
    OD_SUMMARY_UNIT_TOTAL_P95_MS      = 1u << 11
} od_summary_flags;

typedef struct od_session_summary {
    uint32_t present;
    uint64_t total_units; /* admitted inputs; may exceed the number of decisions */
    uint64_t speak_units, listen_units, listen_with_tail_units;
    uint64_t dropped_turns, dropped_units, kv_peak_used;
    double first_pcm_ms, decision_p50_ms, decision_p95_ms, unit_total_p50_ms, unit_total_p95_ms;
} od_session_summary;

typedef enum od_stage { OD_ENCODE, OD_LLM, OD_TTS, OD_TOKEN2WAV } od_stage;
typedef enum od_decision { OD_LISTEN, OD_SPEAK, OD_LISTEN_WITH_TAIL } od_decision;

typedef struct od_kv_telemetry {
    int32_t used, capacity, system_preserved, dropped_turns, dropped_units;
    uint64_t revision; /* starts at 0; increments at rollback or window eviction */
    uint64_t rolled_back_units, rolled_back_tokens; /* affected units and removed assistant text tokens */
} od_kv_telemetry;

typedef struct od_vision_event {
    double transition_ms; /* same offset as vision_transition_ms */
    int32_t loaded;
    od_vision_tier requested_tier, effective_tier;
    int32_t requested_stride, effective_stride;
    od_pressure_level pressure;
    const char* reason;    /* static policy reason, even when text describes a failure */
    const char* operation; /* command name, NULL for automatic policy changes */
} od_vision_event;

typedef struct od_event {
    od_event_kind kind;
    const char* session_id;
    uint64_t unit_seq;        /* input/credit/stage; an EOF tail has its own output-only ID */
    uint64_t epoch;
    int32_t prefetch;         /* OD_INPUT_CREDIT while the prior CPU vocoder runs */
    od_stage stage;           /* OD_STAGE */
    od_decision decision;     /* OD_DECISION */
    const char* text;         /* OD_DECISION, OD_FAULTED or OD_VISION_STATE; read text_size bytes */
    size_t text_size;
    const int16_t* pcm;       /* OD_AUDIO_PCM, owned by the session, not an inference buffer */
    size_t frames;
    int32_t final;
    int32_t has_kv;
    od_kv_telemetry kv;
    uint64_t admitted, committed; /* OD_CLOSED */
    int32_t aborted;             /* OD_CLOSED after an explicit abort */
    int32_t force_listen;        /* OD_FORCE_LISTEN_CHANGED */
    od_status fault;              /* OD_FAULTED or OD_VISION_STATE: status of deferred request */
    int32_t has_metrics;
    od_unit_metrics metrics;
    int32_t has_summary;          /* OD_CLOSED: fields selected by summary.present */
    union {
        od_session_summary summary;
        double vision_transition_ms; /* OD_VISION_STATE; 0 if no physical change */
        od_vision_event vision;      /* OD_VISION_STATE snapshot at the barrier */
    };
} od_event;

/* These factories return by value. Use new symbols for the extended layouts;
 * the library still exports the original symbols for existing binaries. */
od_bundle_options od_default_bundle_options_v2(void);
od_session_options od_default_session_options_v2(void);
od_vision_policy od_default_vision_policy(void);
#ifndef OMNI_DUPLEX_DEFINE_LEGACY_DEFAULTS
static inline od_bundle_options od_default_bundle_options(void) { return od_default_bundle_options_v2(); }
static inline od_session_options od_default_session_options(void) { return od_default_session_options_v2(); }
#endif

/* All handle operations belong to the creating thread. Bundle open and session
 * create perform synchronous preparation; commands and poll never wait for a
 * running inference job. Vision transitions run synchronously at safe points.
 * Only one live session may lease a bundle. */
od_status od_bundle_open(const od_bundle_options*, od_bundle** out);
od_status od_bundle_destroy(od_bundle*);
/* Idle bundle only. Re-encodes reference WAV through APM and updates Token2Wav
 * prompt source without reloading LLM/APM/TTS/Token2Wav weights. Zero disk writes.
 * Optional out_transition_ms reports wall ms (0 on no-op). */
od_status od_bundle_set_voice(od_bundle*, const od_voice_profile* profile, double* out_transition_ms);
/* Idle bundle only. Optional timing is set to wall ms on change, 0 on no-op. */
od_status od_bundle_set_vision(od_bundle*, int32_t enabled, double* out_transition_ms);
od_status od_bundle_vision_loaded(const od_bundle*, int32_t* out_loaded);
od_status od_session_create(od_bundle*, const od_session_options*, od_session** out);
od_status od_session_command(od_session*, od_command);
od_status od_session_set_listen_prob_scale(od_session*, float scale);

/* Sets requested tier/stride; adaptive rules may cap the effective tier.
 * If Encode owns VPM, or a request would unload VPM needed by a queued
 * image-only unit, returns OD_AGAIN (accepted, timing 0). The latest valid
 * request wins and is applied by poll at Encode retirement.
 * OD_VISION_STATE reports actual state, timing and
 * diagnostic text on failure. Until then, vision_state reports the old state.
 * Effective stride is 0 for audio-only, 1 for full; only throttled uses stride. */
od_status od_session_set_vision_tier(od_session*, od_vision_tier tier, int32_t stride, double* out_transition_ms);
od_status od_session_set_vision_policy(od_session*, const od_vision_policy*);
/* Critical begins the normal suspend drain immediately, even if VPM unload
 * is deferred. No pressure change ever resumes a suspended session. */
od_status od_session_set_pressure(od_session*, od_pressure_level level, double* out_transition_ms);
od_status od_session_vision_state(const od_session*, int32_t* out_loaded, od_vision_tier* out_tier, int32_t* out_stride);
/* All outputs required. Reason points to static storage. */
od_status od_session_vision_detail(const od_session*, int32_t* out_loaded,
                                   od_vision_tier* out_requested_tier, int32_t* out_requested_stride,
                                   od_vision_tier* out_effective_tier, int32_t* out_effective_stride,
                                   od_pressure_level* out_pressure, const char** out_reason);

/* Cumulative actually played mono frames for a live (unit_seq, epoch) from
 * OD_AUDIO_PCM. Equal updates are idempotent. Regressions, counts beyond
 * delivered frames, gaps over earlier delivered units of the same epoch,
 * unknown/evicted units and epochs cut by an interrupt
 * return OD_INVALID_ARGUMENT (no clamping). Send the latest ack BEFORE
 * interrupt/force-listen. Accepted while active, draining or suspended. */
od_status od_session_ack_playback(od_session*, uint64_t unit_seq, uint64_t epoch, uint64_t played_frames);

/* Copy exactly one mono PCM16 input from the most recently issued credit. Both
 * seq and epoch must match. A disturbance revokes unused credits. */
od_status od_session_push(od_session*, uint64_t seq, uint64_t epoch,
                          const int16_t* pcm, size_t frames, uint32_t flags);
/* Optional JPEG/PNG bytes, copied on admission, selected at Encode dispatch. */
od_status od_session_push_media(od_session*, uint64_t seq, uint64_t epoch,
                                const int16_t* pcm, size_t frames,
                                const uint8_t* image_bytes, size_t image_size, uint32_t flags);

typedef struct od_media_unit {
    size_t struct_size;
    const int16_t* pcm;
    size_t pcm_frames;          /* 0 or OD_PCM_INPUT_FRAMES */
    const uint8_t* image_bytes; /* optional JPEG/PNG */
    size_t image_size;          /* <= OD_MAX_IMAGE_BYTES */
    int32_t max_slice_nums;     /* 0 or 1 = overview only; 2..9 limits tiles, excluding the overview */
    const char* user_text;      /* optional UTF-8 without NUL bytes, interpreted literally */
    size_t user_text_size;      /* <= OD_MAX_TEXT_BYTES */
    uint32_t flags;             /* OD_FORCE_LISTEN */
} od_media_unit;

od_media_unit od_default_media_unit(void);
/* Same credit contract as od_session_push. Copies at least one supplied
 * modality on admission. Image-only units require active vision. */
od_status od_session_push_unit(od_session*, uint64_t seq, uint64_t epoch, const od_media_unit* unit);

/* Drive the controller and deliver one event, or OD_AGAIN if none is ready.
 * Event pointers remain valid until the next successful poll or destroy. */
od_status od_session_poll(od_session*, od_event* out);

/* Register a borrowed non-blocking pipe write fd to wake the owner's poll loop
 * when background worker work finishes or CPU vocoder prefetch starts. Passing
 * -1 disables wakeups. The session never closes the fd. */
od_status od_session_set_wake_fd(od_session*, int fd);

/* A started session must reach OD_CLOSED or safely fail before destruction.
 * OD_QUARANTINED means unknown device work: retain handles and terminate the
 * containing Helper process. Do not destroy or reuse the bundle. */
od_status od_session_destroy(od_session*);

/* Optional diagnostic, borrowed until the next failing call on this thread. */
const char* od_last_error(void);

#ifdef __cplusplus
}
#endif
#endif
