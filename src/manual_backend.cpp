#include "omni/manual_backend.hpp"

#include <algorithm>
#include <stdexcept>
#include <type_traits>

namespace omni {

Event completion_event(const BackendCompletion& completion) {
    switch (completion.token.job.stage) {
    case Stage::Encode: return events::CompleteEncode{completion.token};
    case Stage::LLM: return events::CompleteLlm{completion.token, completion.decision};
    case Stage::TTS: return events::CompleteTts{completion.token};
    case Stage::T2W: return events::CompleteT2w{completion.token, completion.has_pcm};
    }
    throw std::invalid_argument("unknown backend completion stage");
}

ManualBackend::ManualBackend(RuntimeId runtime_id, std::size_t capacity)
    : runtime_id_(runtime_id), capacity_(capacity) {
    if (runtime_id == 0 || capacity == 0) {
        throw std::invalid_argument("manual backend requires runtime identity and positive capacity");
    }
    pending_.reserve(capacity);
    ready_.reserve(capacity);
    seen_tokens_.reserve(capacity);
}

SubmitStatus ManualBackend::try_submit(const JobToken& token) {
    if (token.runtime_id != runtime_id_) return SubmitStatus::WrongRuntime;
    const Job& job = token.job;
    const bool known_stage = job.stage == Stage::Encode || job.stage == Stage::LLM
                          || job.stage == Stage::TTS || job.stage == Stage::T2W;
    if (!known_stage || job.id == 0 || job.epoch == 0 || job.gate != Life::Active
        || (job.stage == Stage::Encode && (job.slot != 0 || job.lease != 0))
        || (job.stage != Stage::Encode && (job.slot == 0 || job.lease == 0))) {
        return SubmitStatus::Invalid;
    }
    if (std::find(seen_tokens_.begin(), seen_tokens_.end(), token) != seen_tokens_.end()) {
        return SubmitStatus::Duplicate;
    }
    if (outstanding() >= capacity_) return SubmitStatus::CapacityExceeded;

    // Record lifetime acceptance first: this is the only potentially allocating
    // append. Its failure leaves the ledger and outstanding queues unchanged.
    // pending_ was reserved to capacity_ by the constructor; the capacity guard
    // above and non-throwing token copy make the following append non-throwing.
    static_assert(std::is_nothrow_copy_constructible_v<JobToken>);
    seen_tokens_.push_back(token);
    pending_.push_back(token);
    return SubmitStatus::Accepted;
}

void ManualBackend::notify_cancel(Epoch new_epoch) noexcept {
    observed_epoch_ = std::max(observed_epoch_, new_epoch);
}

bool ManualBackend::complete(const JobToken& token, Decision decision) {
    if (decision != Decision::Listen && decision != Decision::Speak && decision != Decision::ListenWithTail) return false;
    const auto it = std::find(pending_.begin(), pending_.end(), token);
    if (it == pending_.end()) return false;
    // Enqueue first so any allocation failure leaves the original job pending.
    ready_.push_back(BackendCompletion{token, decision});
    pending_.erase(it);
    return true;
}

std::optional<BackendCompletion> ManualBackend::poll_completion() {
    if (ready_.empty()) return std::nullopt;
    const auto completion = ready_.front();
    ready_.erase(ready_.begin());
    return completion;
}

}  // namespace omni
