#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace omni {

using Id = std::uint64_t;
using Epoch = std::uint64_t;
using Lease = std::uint64_t;
using RuntimeId = std::uint64_t;

// Default: finite reference scenario, exactly the eight constants of
// OmniDuplexRuntime.tla. Values and 3 + interrupt_budget + suspend_budget must
// fit a signed 32-bit TLC integer. In rolling mode only the capacities and
// allow_faults apply; there are no scenario input or disturbance budgets.
struct Config {
    Id num_inputs = 2;
    Id num_slots = 1;
    Id input_capacity = 2;
    Id audio_capacity = 1;
    Id max_jobs = 2;
    Id interrupt_budget = 1;
    Id suspend_budget = 0;
    bool allow_faults = false;
    bool rolling = false;
    bool operator==(const Config&) const = default;
};

enum class Life { Uninit, Active, Draining, Suspended, Closing, Closed, Failed, Quarantined };
enum class Phase { Listening, Speaking };
enum class Stage { Encode, LLM, TTS, T2W };
enum class InputState { Absent, Queued, Encoding, Encoded, LLM, Done, Aborted };
enum class ChunkState { None, Hidden, TTS, Tokens, T2W, Ready, Queued, RenderPending, Rendered, Cancelled, Buffered };
enum class SlotState { Free, LLM, Hidden, TTS, Tokens, T2W, Ready, Retiring };
enum class StopReason { None, Close, Fault };
enum class Decision { Speak, Listen, ListenWithTail };
enum class Detail { None, Speak, Listen, Accept, Drop, ListenWithTail, Buffered };
enum class ActionKind {
    Init, InitSystem, AdmitInput, StartEncode, StartLlm, StartTts, StartT2w,
    CompleteEncode, CompleteLlm, CompleteTts, CompleteT2w, PublishAudio,
    ReclaimSlot, BeginRender, CommitRender, UserInterrupt, BeginSuspend,
    CompleteSuspend, Resume, RequestClose, FinishScenario, ReportFault,
    CompleteClose, Quarantine, SealSpeech
};

std::string_view to_string(Life) noexcept;
std::string_view to_string(Phase) noexcept;
std::string_view to_string(Stage) noexcept;
std::string_view to_string(InputState) noexcept;
std::string_view to_string(ChunkState) noexcept;
std::string_view to_string(SlotState) noexcept;
std::string_view to_string(StopReason) noexcept;
std::string_view to_string(Decision) noexcept;
std::string_view to_string(Detail) noexcept;
std::string_view to_string(ActionKind) noexcept;

// Exact TLA job record. IDs are one-based; slot == 0 is the Encode sentinel.
struct Job {
    Stage stage = Stage::Encode;
    Id id = 0;
    Epoch epoch = 0;
    Id slot = 0;
    Lease lease = 0;
    Life gate = Life::Uninit;
    bool operator==(const Job&) const = default;
};

// Runtime identity is an implementation-side namespace, outside the one-session
// TLA projection. Full value matching rejects stale, duplicate and foreign jobs.
// This is a correctness capability, not a security boundary against a caller
// who can copy and deliberately forge the entire value of a valid token.
struct JobToken {
    RuntimeId runtime_id = 0;
    Job job;
    bool operator==(const JobToken&) const = default;
};

struct Publication {
    Id id = 0;
    Epoch produced_epoch = 0;
    Epoch accepted_epoch = 0;
    bool operator==(const Publication&) const = default;
};

struct TraceEvent {
    ActionKind kind = ActionKind::Init;
    Id id = 0;
    Detail detail = Detail::None;
    bool operator==(const TraceEvent&) const = default;
};

// In finite mode this is the TLA record s, with snake_case spelling and
// input[id - 1], chunk[id - 1], etc. In rolling mode the three parallel media
// vectors instead follow rolling.ids (sorted absolute IDs). Slot vectors always
// use slot - 1. Full publication and render histories exist only in finite mode.
struct State {
    struct RollingLedger {
        std::vector<Id> ids;
        Id last_rendered = 0; // output order watermark, not a contiguous prefix
        bool operator==(const RollingLedger&) const = default;
    };

    Life life = Life::Uninit;
    Phase phase = Phase::Listening;
    Epoch epoch = 0;
    Id interrupts = 0;
    Id suspends = 0;
    Id admitted = 0;
    Id committed = 0;
    std::vector<InputState> input;
    std::vector<ChunkState> chunk;
    std::vector<Epoch> chunk_epoch;
    std::vector<SlotState> slot_state;
    std::vector<Id> slot_owner;
    std::vector<Lease> slot_lease;
    std::vector<Job> jobs;
    std::vector<Id> audio_q;
    Id render_pending = 0;
    std::vector<Publication> published;
    std::vector<Publication> rendered;
    Id dispatch_cursor = 1;
    StopReason stop_reason = StopReason::None;
    std::optional<RollingLedger> rolling;

    // A pruned record (or ID outside the ledger) has no chunk state.
    [[nodiscard]] std::optional<ChunkState> chunk_for(Id id) const noexcept;
    bool operator==(const State&) const = default;
};

struct Snapshot {
    State state;
    TraceEvent event;
    bool operator==(const Snapshot&) const = default;
};

namespace events {
struct InitSystem {};
struct AdmitInput {};
struct SealSpeech {}; // Explicit EOF with an open turn, after all admitted media settles.
struct StartEncode {};
struct StartLlm {};
struct StartTts {};
struct StartT2w {};
struct CompleteEncode { JobToken token; };
struct CompleteLlm { JobToken token; Decision decision = Decision::Listen; };
struct CompleteTts { JobToken token; };
struct CompleteT2w { JobToken token; bool has_pcm = true; };
struct PublishAudio { Id id = 0; };
struct ReclaimSlot { Id slot = 0; };
struct BeginRender {};
struct CommitRender {};
struct UserInterrupt {};
struct BeginSuspend {};
struct CompleteSuspend {};
struct Resume {};
struct RequestClose {};
struct FinishScenario {};
struct ReportFault {};
struct CompleteClose {};
struct Quarantine {};
struct TerminalStutter {};
} // namespace events

using Event = std::variant<
    events::InitSystem, events::AdmitInput, events::SealSpeech,
    events::StartEncode, events::StartLlm, events::StartTts, events::StartT2w,
    events::CompleteEncode, events::CompleteLlm, events::CompleteTts, events::CompleteT2w,
    events::PublishAudio, events::ReclaimSlot, events::BeginRender, events::CommitRender,
    events::UserInterrupt, events::BeginSuspend, events::CompleteSuspend, events::Resume,
    events::RequestClose, events::FinishScenario, events::ReportFault, events::CompleteClose,
    events::Quarantine, events::TerminalStutter>;

namespace effects {
struct SubmitJob { JobToken token; };
struct JobRetired { JobToken token; };
struct AudioAccepted { Publication audio; };
struct AudioDropped { Publication audio; };
struct CancelEpoch { Epoch old_epoch = 0; Epoch new_epoch = 0; ActionKind cause = ActionKind::UserInterrupt; };
} // namespace effects

using Effect = std::variant<effects::SubmitJob, effects::JobRetired,
                            effects::AudioAccepted, effects::AudioDropped, effects::CancelEpoch>;

enum class ApplyStatus { Applied, Stuttered, Blocked, Invalid, WrongThread, InvariantViolation };
std::string_view to_string(ApplyStatus) noexcept;

struct ApplyResult {
    ApplyStatus status = ApplyStatus::Blocked;
    std::string message;
    std::vector<Effect> effects;
    [[nodiscard]] bool applied() const noexcept { return status == ApplyStatus::Applied; }
};

struct ValidationResult {
    bool ok = true;
    std::vector<std::string> violations;
};

// Checks model invariants in the chosen ledger mode. It does not prove
// reachability, fairness, or trace compatibility.
ValidationResult validate_snapshot(const Snapshot&, const Config&);

class Runtime {
public:
    explicit Runtime(Config config);
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;
    ~Runtime() = default; // Never marks device work complete or frees a backend resource.

    [[nodiscard]] const Config& config() const noexcept { return config_; }
    [[nodiscard]] RuntimeId runtime_id() const noexcept { return runtime_id_; }

    // The constructing thread is the sole state owner. Read APIs throw
    // std::logic_error on another thread; apply returns WrongThread without
    // reading the mutable state. Completion callbacks must post to this owner.
    [[nodiscard]] const State& state() const;
    [[nodiscard]] bool can_apply(const Event& event) const;
    [[nodiscard]] Snapshot snapshot() const;
    [[nodiscard]] std::vector<Event> enabled_events() const;
    [[nodiscard]] ValidationResult validate() const;

    // Every Applied result commits one action (plus any rolling ledger cleanup)
    // and updates event once. Finite mode preserves the exact TLA projection.
    // TerminalStutter returns Stuttered, leaving the entire Snapshot unchanged.
    // Blocked/Invalid/WrongThread/InvariantViolation never change the Snapshot.
    // Allocation failures may throw, also with the original state unchanged.
    [[nodiscard]] ApplyResult apply(const Event&);

private:
    [[nodiscard]] bool on_owner_thread() const noexcept;
    void require_owner_thread() const;
    Config config_;
    RuntimeId runtime_id_;
    std::thread::id owner_thread_;
    Snapshot current_;
    Snapshot scratch_;
};

} // namespace omni
