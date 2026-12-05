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
} od_bundle_options;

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
} od_session_options;

typedef enum od_command {
    OD_START, OD_INTERRUPT, OD_SUSPEND, OD_RESUME, OD_FORCE_LISTEN_ON, OD_FORCE_LISTEN_OFF,
    OD_FINISH, OD_ABORT
} od_command;

typedef enum od_event_kind {
    OD_SESSION_READY, OD_INPUT_CREDIT, OD_STAGE, OD_DECISION, OD_AUDIO_PCM,
    OD_INTERRUPTED, OD_SUSPENDED, OD_RESUMED, OD_CLOSED, OD_FAULTED, OD_INPUT_IDLE, OD_FORCE_LISTEN_CHANGED,
    OD_UNIT_METRICS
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
    OD_METRIC_RTF         = 1u << 9
};

typedef struct od_unit_metrics {
    uint32_t present;
    double ms_apm, ms_vpm, ms_llm_prefill, ms_llm_decode, ms_tts, ms_t2w_mel, ms_t2w_vocoder, ms_unit_wall;
    int32_t pending_units;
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

typedef struct od_event {
    od_event_kind kind;
    const char* session_id;
    uint64_t unit_seq;        /* input/credit/stage; an EOF tail has its own output-only ID */
    uint64_t epoch;
    int32_t prefetch;         /* OD_INPUT_CREDIT while the prior CPU vocoder runs */
    od_stage stage;           /* OD_STAGE */
    od_decision decision;     /* OD_DECISION */
    const char* text;         /* OD_DECISION or OD_FAULTED; read text_size bytes */
    size_t text_size;
    const int16_t* pcm;       /* OD_AUDIO_PCM, owned by the session, not an inference buffer */
    size_t frames;
    int32_t final;
    int32_t has_kv;
    od_kv_telemetry kv;
    uint64_t admitted, committed; /* OD_CLOSED */
    int32_t aborted;             /* OD_CLOSED after an explicit abort */
    int32_t force_listen;        /* OD_FORCE_LISTEN_CHANGED */
    od_status fault;              /* OD_FAULTED: OD_ERROR or OD_QUARANTINED */
    int32_t has_metrics;
    od_unit_metrics metrics;
    int32_t has_summary;          /* OD_CLOSED: fields selected by summary.present */
    od_session_summary summary;
} od_event;

od_bundle_options od_default_bundle_options(void);
od_session_options od_default_session_options(void);

/* All handle operations belong to the creating thread. Bundle open and session
 * create perform synchronous preparation; commands and poll never wait for a
 * running inference job. Only one live session may lease a bundle. */
od_status od_bundle_open(const od_bundle_options*, od_bundle** out);
od_status od_bundle_destroy(od_bundle*);
od_status od_session_create(od_bundle*, const od_session_options*, od_session** out);
od_status od_session_command(od_session*, od_command);
od_status od_session_set_listen_prob_scale(od_session*, float scale);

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

/* Drive the controller and deliver one event, or OD_AGAIN if none is ready.
 * Event pointers remain valid until the next successful poll or destroy. */
od_status od_session_poll(od_session*, od_event* out);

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
