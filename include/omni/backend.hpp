#pragma once

#include "omni/runtime.hpp"

#include <optional>

namespace omni {

enum class SubmitStatus { Accepted, CapacityExceeded, Duplicate, WrongRuntime, Invalid };

// A completion is a resource-safety assertion: the backend and all auxiliary
// copies have stopped accessing the job's resources. It is not merely enqueue
// success or a request to cancel. No tensor or inference implementation is here.
struct BackendCompletion {
    JobToken token;
    Decision decision = Decision::Listen; // Meaningful only for an LLM job.
    bool has_pcm = true; // T2W can safely finish before a full PCM window is available.
};

Event completion_event(const BackendCompletion& completion);

// Owner-thread adapter boundary. A real asynchronous implementation must marshal
// its callbacks into a completion mailbox consumed by this same owner. Errors
// are explicit ReportFault events; subsequent safe completions are separate.
class BackendPort {
public:
    virtual ~BackendPort() = default;
    virtual SubmitStatus try_submit(const JobToken& token) = 0;
    virtual void notify_cancel(Epoch new_epoch) noexcept = 0;
    virtual std::optional<BackendCompletion> poll_completion() = 0;
};

}  // namespace omni
