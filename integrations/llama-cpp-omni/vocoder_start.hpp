#pragma once

#include <atomic>

namespace omni::staged {
struct Token2WavTimings {
    double mel_ms = 0.0;
    double vocoder_ms = 0.0;
    bool has_mel = false;
    bool has_vocoder = false;
};

// Bound only for the duration of a staged waveform call, on its own thread.
extern thread_local std::atomic_bool* cpu_vocoder_active;
extern thread_local void (*cpu_vocoder_wake)(void*);
extern thread_local void* cpu_vocoder_wake_ctx;
extern thread_local Token2WavTimings* t2w_timings;
}
