#pragma once

#include <atomic>

namespace omni::staged {
// Bound only for the duration of a staged waveform call, on its own thread.
inline thread_local std::atomic_bool* cpu_vocoder_active = nullptr;
}
