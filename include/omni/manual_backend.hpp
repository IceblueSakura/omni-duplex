#pragma once

#include "omni/backend.hpp"

#include <cstddef>
#include <vector>

namespace omni {

// Deterministic, single-threaded test double. Jobs remain outstanding until the
// driver explicitly completes them. Cancelling never erases pending references.
// An accepted token is remembered for this adapter's entire lifetime, including
// after its completion is polled. Rejected submissions do not enter that ledger.
// No model loading, numerical inference, GPU calls, PCM allocation or threads.
class ManualBackend final : public BackendPort {
public:
    ManualBackend(RuntimeId runtime_id, std::size_t capacity);
    SubmitStatus try_submit(const JobToken& token) override;
    void notify_cancel(Epoch new_epoch) noexcept override;
    std::optional<BackendCompletion> poll_completion() override;

    bool complete(const JobToken& token, Decision decision = Decision::Listen);
    [[nodiscard]] const std::vector<JobToken>& pending() const noexcept { return pending_; }
    [[nodiscard]] std::size_t ready_count() const noexcept { return ready_.size(); }
    [[nodiscard]] std::size_t outstanding() const noexcept { return pending_.size() + ready_.size(); }
    [[nodiscard]] Epoch observed_epoch() const noexcept { return observed_epoch_; }

private:
    RuntimeId runtime_id_;
    std::size_t capacity_;
    Epoch observed_epoch_ = 0;
    std::vector<JobToken> pending_;
    std::vector<BackendCompletion> ready_;
    std::vector<JobToken> seen_tokens_;
};

}  // namespace omni
