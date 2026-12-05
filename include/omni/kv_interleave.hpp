#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace omni {

enum class KvRecovery { Ready, Recovering };

// Owner-thread state. Issuing a ticket admits one physical writer; invalidation
// closes admission but cannot retire that writer. Only its join may do so.
class KvWriterFence {
public:
    bool submit() noexcept;
    void invalidate() noexcept;
    bool finish(bool eligible = true);
    bool replayable() const noexcept { return !job.active && recovery == KvRecovery::Recovering; }
    void replayed();

    struct Job { bool active = false; std::uint64_t revision = 0; };
    struct Completion {
        bool committed;
        std::uint64_t job_revision, observed_revision;
        KvRecovery observed_recovery;
    };
    const Job& writer() const noexcept { return job; }
    std::uint64_t revision() const noexcept { return current_revision; }
    KvRecovery state() const noexcept { return recovery; }
    const std::optional<Completion>& last_completion() const noexcept { return completion; }

private:
    Job job;
    std::uint64_t current_revision = 0;
    KvRecovery recovery = KvRecovery::Ready;
    std::optional<Completion> completion;
};

struct PlaybackProgress {
    std::uint32_t emitted_frames = 0;
    std::uint32_t played_frames = 0;
    bool final = false;

    bool acknowledge(std::uint64_t frames) noexcept;
    std::uint32_t heard_prefix(std::uint32_t text_tokens) const noexcept;
};

// Model-free reference ledger for KvInterleave.tla. Event 0 is the immutable
// system prefix. An output's extent refines a symbolic event into text tokens;
// partial acknowledgement preserves the same identity with a shorter extent.
// This reference retains history for invariant/trace checking. Native replay
// retains only the live unit payloads and uses the same fence/ack arithmetic.
class KvInterleave {
public:
    using Id = std::uint64_t;
    enum class Kind { Input, Output };
    enum class Scenario { Open, Closing, Closed };
    struct Piece {
        Id id;
        std::uint32_t extent;
        bool operator==(const Piece&) const = default;
    };
    struct Plan {
        std::size_t rollback_index; // in old kv, including the system prefix
        std::vector<Piece> replay;
    };
    struct Snapshot {
        std::vector<Id> ledger, accepted_inputs, acknowledged_outputs, cancelled_outputs, applied, forgotten;
        Id job_event;
        std::uint64_t interrupt_count;
    };

    explicit KvInterleave(std::size_t capacity);
    Id accept_input();
    Id propose_output(std::uint32_t tokens = 1);
    bool submit_next();
    bool finish_job(); // false for stale completion
    bool acknowledge_output(Id id, std::uint32_t tokens);
    bool interrupt();
    bool prune_kv();
    std::optional<Plan> replay_plan() const;
    bool replay();
    bool close_input();
    bool complete_scenario();

    const auto& projection() const { return kv; }
    const auto& writer_fence() const { return fence; }
    Scenario phase() const { return scenario; }
    Snapshot snapshot() const;
    std::vector<const char*> invariant_violations() const;

private:
    struct Event {
        Kind kind;
        std::uint32_t extent;
        std::uint32_t heard = 0;
        bool applied = false;
        bool forgotten = false;
        bool cancelled = false;
        bool acknowledged() const { return kind == Kind::Output && heard == extent; }
    };
    Id append(Kind kind, std::uint32_t extent);
    Event& event(Id id) { return events.at(id - 1); }
    const Event& event(Id id) const { return events.at(id - 1); }
    Id pending() const;
    std::vector<Piece> expected_kv() const;

    std::size_t capacity;
    Scenario scenario = Scenario::Open;
    std::vector<Event> events;
    std::vector<Id> ledger, accepted_inputs;
    std::vector<Piece> kv{{0, 1}};
    KvWriterFence fence;
    Id job_event = 0;
    std::uint64_t interrupts = 0;
};

} // namespace omni
