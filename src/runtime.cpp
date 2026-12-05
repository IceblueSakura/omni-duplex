#include "omni/runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace omni {

#define OMNI_ENUM_CASE(name) case E::name: return #name

std::string_view to_string(Life value) noexcept {
    using E = Life;
    switch (value) {
        OMNI_ENUM_CASE(Uninit); OMNI_ENUM_CASE(Active); OMNI_ENUM_CASE(Draining);
        OMNI_ENUM_CASE(Suspended); OMNI_ENUM_CASE(Closing); OMNI_ENUM_CASE(Closed);
        OMNI_ENUM_CASE(Failed); OMNI_ENUM_CASE(Quarantined);
    }
    return "<invalid>";
}
std::string_view to_string(Phase value) noexcept {
    using E = Phase;
    switch (value) { OMNI_ENUM_CASE(Listening); OMNI_ENUM_CASE(Speaking); }
    return "<invalid>";
}
std::string_view to_string(Stage value) noexcept {
    using E = Stage;
    switch (value) { OMNI_ENUM_CASE(Encode); OMNI_ENUM_CASE(LLM); OMNI_ENUM_CASE(TTS); OMNI_ENUM_CASE(T2W); }
    return "<invalid>";
}
std::string_view to_string(InputState value) noexcept {
    using E = InputState;
    switch (value) {
        OMNI_ENUM_CASE(Absent); OMNI_ENUM_CASE(Queued); OMNI_ENUM_CASE(Encoding);
        OMNI_ENUM_CASE(Encoded); OMNI_ENUM_CASE(LLM); OMNI_ENUM_CASE(Done); OMNI_ENUM_CASE(Aborted);
    }
    return "<invalid>";
}
std::string_view to_string(ChunkState value) noexcept {
    using E = ChunkState;
    switch (value) {
        OMNI_ENUM_CASE(None); OMNI_ENUM_CASE(Hidden); OMNI_ENUM_CASE(TTS);
        OMNI_ENUM_CASE(Tokens); OMNI_ENUM_CASE(T2W); OMNI_ENUM_CASE(Ready);
        OMNI_ENUM_CASE(Queued); OMNI_ENUM_CASE(RenderPending);
        OMNI_ENUM_CASE(Rendered); OMNI_ENUM_CASE(Cancelled); OMNI_ENUM_CASE(Buffered);
    }
    return "<invalid>";
}
std::string_view to_string(SlotState value) noexcept {
    using E = SlotState;
    switch (value) {
        OMNI_ENUM_CASE(Free); OMNI_ENUM_CASE(LLM); OMNI_ENUM_CASE(Hidden);
        OMNI_ENUM_CASE(TTS); OMNI_ENUM_CASE(Tokens); OMNI_ENUM_CASE(T2W);
        OMNI_ENUM_CASE(Ready); OMNI_ENUM_CASE(Retiring);
    }
    return "<invalid>";
}
std::string_view to_string(StopReason value) noexcept {
    using E = StopReason;
    switch (value) { OMNI_ENUM_CASE(None); OMNI_ENUM_CASE(Close); OMNI_ENUM_CASE(Fault); }
    return "<invalid>";
}
std::string_view to_string(Decision value) noexcept {
    using E = Decision;
    switch (value) { OMNI_ENUM_CASE(Speak); OMNI_ENUM_CASE(Listen); OMNI_ENUM_CASE(ListenWithTail); }
    return "<invalid>";
}
std::string_view to_string(Detail value) noexcept {
    using E = Detail;
    switch (value) {
        case E::None: return "";
        OMNI_ENUM_CASE(Speak); OMNI_ENUM_CASE(Listen); OMNI_ENUM_CASE(Accept); OMNI_ENUM_CASE(Drop);
        OMNI_ENUM_CASE(ListenWithTail); OMNI_ENUM_CASE(Buffered);
    }
    return "<invalid>";
}
std::string_view to_string(ActionKind value) noexcept {
    using E = ActionKind;
    switch (value) {
        OMNI_ENUM_CASE(Init); OMNI_ENUM_CASE(InitSystem); OMNI_ENUM_CASE(AdmitInput);
        OMNI_ENUM_CASE(SealSpeech);
        OMNI_ENUM_CASE(StartEncode); OMNI_ENUM_CASE(StartLlm); OMNI_ENUM_CASE(StartTts);
        OMNI_ENUM_CASE(StartT2w); OMNI_ENUM_CASE(CompleteEncode); OMNI_ENUM_CASE(CompleteLlm);
        OMNI_ENUM_CASE(CompleteTts); OMNI_ENUM_CASE(CompleteT2w); OMNI_ENUM_CASE(PublishAudio);
        OMNI_ENUM_CASE(ReclaimSlot); OMNI_ENUM_CASE(BeginRender); OMNI_ENUM_CASE(CommitRender);
        OMNI_ENUM_CASE(UserInterrupt); OMNI_ENUM_CASE(BeginSuspend); OMNI_ENUM_CASE(CompleteSuspend);
        OMNI_ENUM_CASE(Resume); OMNI_ENUM_CASE(RequestClose); OMNI_ENUM_CASE(FinishScenario);
        OMNI_ENUM_CASE(ReportFault); OMNI_ENUM_CASE(CompleteClose); OMNI_ENUM_CASE(Quarantine);
    }
    return "<invalid>";
}
std::string_view to_string(ApplyStatus value) noexcept {
    using E = ApplyStatus;
    switch (value) {
        OMNI_ENUM_CASE(Applied); OMNI_ENUM_CASE(Stuttered); OMNI_ENUM_CASE(Blocked);
        OMNI_ENUM_CASE(Invalid); OMNI_ENUM_CASE(WrongThread); OMNI_ENUM_CASE(InvariantViolation);
    }
    return "<invalid>";
}
#undef OMNI_ENUM_CASE

namespace {

template<class... Functions> struct Overloaded : Functions... { using Functions::operator()...; };
template<class... Functions> Overloaded(Functions...) -> Overloaded<Functions...>;

constexpr Id kMaxModelInteger = static_cast<Id>(std::numeric_limits<std::int32_t>::max());
constexpr Id kMaxRollingInput = std::numeric_limits<Id>::max() - 1; // leave an EOF identity
constexpr Epoch kMaxDisturbedEpoch = std::numeric_limits<Epoch>::max() - 2; // close then fault

std::string_view config_problem(const Config& c) noexcept {
    if (c.num_slots == 0 || c.num_slots > kMaxModelInteger) return "num_slots must be in 1..INT32_MAX";
    if (c.input_capacity == 0 || c.input_capacity > kMaxModelInteger) return "input_capacity must be in 1..INT32_MAX";
    if (c.audio_capacity == 0 || c.audio_capacity > kMaxModelInteger) return "audio_capacity must be in 1..INT32_MAX";
    if (c.max_jobs == 0 || c.max_jobs > kMaxModelInteger) return "max_jobs must be in 1..INT32_MAX";
    if (c.rolling) return {};
    if (c.num_inputs == 0 || c.num_inputs > kMaxModelInteger) return "num_inputs must be in 1..INT32_MAX";
    if (c.interrupt_budget > kMaxModelInteger || c.suspend_budget > kMaxModelInteger)
        return "scenario disturbance budgets must fit a TLC model integer";
    if (c.interrupt_budget + c.suspend_budget > kMaxModelInteger - 3)
        return "3 + interrupt_budget + suspend_budget must fit a TLC model integer";
    return {};
}

RuntimeId new_runtime_id() noexcept {
    static std::atomic<RuntimeId> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

std::size_t index(Id id) noexcept { return static_cast<std::size_t>(id - 1); }

Id media_id(const State& s, std::size_t row) noexcept {
    return s.rolling ? s.rolling->ids[row] : static_cast<Id>(row) + 1;
}

std::optional<std::size_t> find_media(const State& s, Id id) noexcept {
    if (!s.rolling) {
        if (id != 0 && id <= s.input.size()) return index(id);
    } else {
        const auto& ids = s.rolling->ids;
        const auto it = std::lower_bound(ids.begin(), ids.end(), id);
        if (it != ids.end() && *it == id) return static_cast<std::size_t>(it - ids.begin());
    }
    return std::nullopt;
}

// The shared guards/state invariants establish membership before reduction.
std::size_t media_index(const State& s, Id id) { return find_media(s, id).value(); }

bool live_render(const State& s, std::size_t row) noexcept {
    return s.life == Life::Active && s.chunk_epoch[row] == s.epoch && s.chunk[row] == ChunkState::RenderPending;
}

void append_media(State& s, Id id) {
    if (!s.rolling) return; // finite scenario rows are preallocated
    s.rolling->ids.push_back(id);
    s.input.push_back(InputState::Absent);
    s.chunk.push_back(ChunkState::None);
    s.chunk_epoch.push_back(0);
}

bool live_chunk(ChunkState value) noexcept {
    return value == ChunkState::Hidden || value == ChunkState::TTS || value == ChunkState::Tokens
        || value == ChunkState::T2W || value == ChunkState::Ready || value == ChunkState::Queued
        || value == ChunkState::RenderPending;
}

bool owns_slot(ChunkState value) noexcept {
    return value == ChunkState::Hidden || value == ChunkState::TTS || value == ChunkState::Tokens
        || value == ChunkState::T2W || value == ChunkState::Ready;
}

SlotState corresponding_slot(ChunkState value) noexcept {
    switch (value) {
        case ChunkState::Hidden: return SlotState::Hidden;
        case ChunkState::TTS: return SlotState::TTS;
        case ChunkState::Tokens: return SlotState::Tokens;
        case ChunkState::T2W: return SlotState::T2W;
        case ChunkState::Ready: return SlotState::Ready;
        default: return SlotState::Free;
    }
}

bool terminal(Life life) noexcept {
    return life == Life::Closed || life == Life::Failed || life == Life::Quarantined;
}

bool outstanding(InputState input) noexcept {
    return input == InputState::Queued || input == InputState::Encoding
        || input == InputState::Encoded || input == InputState::LLM;
}

std::size_t outstanding_count(const State& s) noexcept {
    return static_cast<std::size_t>(std::count_if(s.input.begin(), s.input.end(), outstanding));
}

bool has_stage(const State& s, Stage stage) noexcept {
    return std::any_of(s.jobs.begin(), s.jobs.end(), [stage](const Job& j) { return j.stage == stage; });
}

bool referenced(const State& s, Id slot) noexcept {
    return std::any_of(s.jobs.begin(), s.jobs.end(), [slot](const Job& j) { return j.slot == slot; });
}

Id first_queued(const State& s) noexcept {
    const auto it = std::find(s.input.begin(), s.input.end(), InputState::Queued);
    return it == s.input.end() ? 0 : media_id(s, static_cast<std::size_t>(it - s.input.begin()));
}

Id first_chunk(const State& s, ChunkState chunk) noexcept {
    for (std::size_t i = 0; i < s.chunk.size(); ++i)
        if (s.chunk[i] == chunk && s.chunk_epoch[i] == s.epoch) return media_id(s, i);
    return 0;
}

Id first_free(const State& s) noexcept {
    const auto it = std::find(s.slot_state.begin(), s.slot_state.end(), SlotState::Free);
    return it == s.slot_state.end() ? 0 : static_cast<Id>(it - s.slot_state.begin()) + 1;
}

Id owner_slot(const State& s, Id input) noexcept {
    const auto it = std::find(s.slot_owner.begin(), s.slot_owner.end(), input);
    return it == s.slot_owner.end() ? 0 : static_cast<Id>(it - s.slot_owner.begin()) + 1;
}

bool quiescent(const State& s) noexcept {
    return s.jobs.empty() && s.audio_q.empty() && s.render_pending == 0
        && std::all_of(s.slot_state.begin(), s.slot_state.end(),
                       [](SlotState slot) { return slot == SlotState::Free; });
}

bool ready_stage(const State& s, const Config& c, Id stage) {
    if (s.life != Life::Active || s.jobs.size() >= c.max_jobs) return false;
    switch (stage) {
        case 1: return first_queued(s) != 0 && !has_stage(s, Stage::Encode);
        case 2: return s.committed < s.admitted
            && s.input[media_index(s, s.committed + 1)] == InputState::Encoded
            && !has_stage(s, Stage::LLM) && first_free(s) != 0;
        case 3: return first_chunk(s, ChunkState::Hidden) != 0 && !has_stage(s, Stage::TTS);
        case 4: return first_chunk(s, ChunkState::Tokens) != 0 && !has_stage(s, Stage::T2W);
        default: return false;
    }
}

Id selected_stage(const State& s, const Config& c) {
    for (Id distance = 0; distance < 4; ++distance) {
        const Id stage = ((s.dispatch_cursor - 1 + distance) % 4) + 1;
        if (ready_stage(s, c, stage)) return stage;
    }
    return 0;
}

bool all_settled_normally(const State& s, const Config& c) noexcept {
    if (s.rolling) {
        return s.admitted == s.committed && std::none_of(s.chunk.begin(), s.chunk.end(), live_chunk);
    }
    if (s.admitted < c.num_inputs && (s.chunk[s.admitted] == ChunkState::None || live_chunk(s.chunk[s.admitted]))) return false;
    for (std::size_t i = 0; i < s.admitted; ++i)
        if (s.input[i] != InputState::Done || live_chunk(s.chunk[i])) return false;
    return true;
}

void trim_media(State& s) {
    if (!s.rolling) return;
    auto& ids = s.rolling->ids;
    std::size_t keep = 0;
    for (std::size_t row = 0; row < ids.size(); ++row) {
        const Id id = ids[row];
        // The EOF identity is greater than admitted/committed and deliberately
        // remains even after its audio settles: it permanently seals admission.
        if (id > s.committed || live_chunk(s.chunk[row]) || id == s.render_pending ||
            std::find(s.audio_q.begin(), s.audio_q.end(), id) != s.audio_q.end() || owner_slot(s, id) != 0 ||
            std::any_of(s.jobs.begin(), s.jobs.end(), [id](const Job& job) { return job.id == id; })) {
            ids[keep] = id;
            s.input[keep] = s.input[row];
            s.chunk[keep] = s.chunk[row];
            s.chunk_epoch[keep] = s.chunk_epoch[row];
            ++keep;
        }
    }
    ids.resize(keep);
    s.input.resize(keep);
    s.chunk.resize(keep);
    s.chunk_epoch.resize(keep);
}

struct Guard {
    ApplyStatus status = ApplyStatus::Applied;
    std::string_view message;
};
Guard blocked(std::string_view message) noexcept { return {ApplyStatus::Blocked, message}; }
Guard invalid(std::string_view message) noexcept { return {ApplyStatus::Invalid, message}; }

Guard check_completion(const State& s, RuntimeId runtime_id, const JobToken& token, Stage stage) noexcept {
    if (token.runtime_id != runtime_id || token.job.stage != stage
        || std::find(s.jobs.begin(), s.jobs.end(), token.job) == s.jobs.end())
        return invalid("completion must match the full outstanding job and runtime identity");
    if (s.life == Life::Quarantined) return blocked("quarantined device work cannot be completed through this session");
    return {};
}

Guard check_event(const State& s, const Config& c, RuntimeId runtime_id, const Event& event) {
    return std::visit(Overloaded{
        [&](events::InitSystem) -> Guard {
            return s.life == Life::Uninit ? Guard{} : blocked("initialization requires Uninit");
        },
        [&](events::AdmitInput) -> Guard {
            if (s.life != Life::Active) return blocked("input admission requires Active");
            if (s.admitted >= (s.rolling ? kMaxRollingInput : c.num_inputs))
                return blocked(s.rolling ? "input identity space exhausted" : "reference scenario input budget exhausted");
            if (s.chunk_for(s.admitted + 1).value_or(ChunkState::None) != ChunkState::None)
                return blocked("input sealed for final speech tail");
            return outstanding_count(s) < c.input_capacity ? Guard{} : blocked("input capacity reached");
        },
        [&](events::SealSpeech) -> Guard {
            if (s.life != Life::Active || s.phase != Phase::Speaking || !quiescent(s) ||
                s.admitted == 0 || s.admitted != s.committed || (!s.rolling && s.admitted >= c.num_inputs) ||
                s.chunk_for(s.admitted + 1).value_or(ChunkState::None) != ChunkState::None)
                return blocked("tail requires a settled speaking turn and a spare output identity");
            return {};
        },
        [&](events::StartEncode) -> Guard {
            return selected_stage(s, c) == 1 ? Guard{} : blocked("Encode is not the selected ready stage");
        },
        [&](events::StartLlm) -> Guard {
            return selected_stage(s, c) == 2 ? Guard{} : blocked("LLM is not the selected ready stage");
        },
        [&](events::StartTts) -> Guard {
            return selected_stage(s, c) == 3 ? Guard{} : blocked("TTS is not the selected ready stage");
        },
        [&](events::StartT2w) -> Guard {
            return selected_stage(s, c) == 4 ? Guard{} : blocked("T2W is not the selected ready stage");
        },
        [&](const events::CompleteEncode& e) { return check_completion(s, runtime_id, e.token, Stage::Encode); },
        [&](const events::CompleteLlm& e) -> Guard {
            if (e.decision != Decision::Speak && e.decision != Decision::Listen && e.decision != Decision::ListenWithTail)
                return invalid("unknown LLM decision");
            return check_completion(s, runtime_id, e.token, Stage::LLM);
        },
        [&](const events::CompleteTts& e) { return check_completion(s, runtime_id, e.token, Stage::TTS); },
        [&](const events::CompleteT2w& e) { return check_completion(s, runtime_id, e.token, Stage::T2W); },
        [&](events::PublishAudio e) -> Guard {
            if (e.id == 0 || e.id > (s.rolling ? s.admitted + 1 : c.num_inputs))
                return invalid("audio input ID is outside the ledger domain");
            if (s.life != Life::Active) return blocked("audio publication requires Active");
            if (s.audio_q.size() >= c.audio_capacity) return blocked("audio queue capacity reached");
            const auto row = find_media(s, e.id);
            if (!row || s.chunk[*row] != ChunkState::Ready || s.chunk_epoch[*row] != s.epoch)
                return blocked("audio chunk is not ready in the active epoch");
            for (std::size_t earlier = 0; earlier < *row; ++earlier)
                if (s.chunk_epoch[earlier] == s.epoch && owns_slot(s.chunk[earlier]))
                    return blocked("an earlier chunk must publish first");
            return {};
        },
        [&](events::ReclaimSlot e) -> Guard {
            if (e.slot == 0 || e.slot > c.num_slots) return invalid("slot ID is outside the scenario domain");
            if (s.life == Life::Quarantined) return blocked("quarantined leases remain retained");
            if (s.slot_state[index(e.slot)] != SlotState::Retiring) return blocked("slot is not Retiring");
            return !referenced(s, e.slot) ? Guard{} : blocked("device work still references the slot");
        },
        [&](events::BeginRender) -> Guard {
            if (s.life == Life::Quarantined) return blocked("render is disabled after quarantine");
            return s.render_pending == 0 && !s.audio_q.empty() ? Guard{} : blocked("no render dequeue is ready");
        },
        [&](events::CommitRender) -> Guard {
            if (s.life == Life::Quarantined) return blocked("render is disabled after quarantine");
            if (s.rolling && s.render_pending != 0 && s.render_pending <= s.rolling->last_rendered &&
                live_render(s, media_index(s, s.render_pending)))
                return {ApplyStatus::InvariantViolation, "OrderedExactlyOnceRender: audio does not follow the watermark"};
            return s.render_pending != 0 ? Guard{} : blocked("no render is pending");
        },
        [&](events::UserInterrupt) -> Guard {
            if (s.life != Life::Active) return blocked("interrupt requires Active");
            if (s.rolling) return s.epoch < kMaxDisturbedEpoch ? Guard{} : blocked("epoch identity space exhausted");
            return s.interrupts < c.interrupt_budget ? Guard{} : blocked("reference scenario interrupt budget exhausted");
        },
        [&](events::BeginSuspend) -> Guard {
            if (s.life != Life::Active) return blocked("suspend requires Active");
            if (s.rolling) return s.epoch < kMaxDisturbedEpoch ? Guard{} : blocked("epoch identity space exhausted");
            return s.suspends < c.suspend_budget ? Guard{} : blocked("reference scenario suspend budget exhausted");
        },
        [&](events::CompleteSuspend) -> Guard {
            return s.life == Life::Draining && quiescent(s) ? Guard{} : blocked("suspend requires complete quiescence");
        },
        [&](events::Resume) -> Guard {
            return s.life == Life::Suspended ? Guard{} : blocked("resume requires Suspended");
        },
        [&](events::RequestClose) -> Guard {
            return s.life == Life::Active || s.life == Life::Draining || s.life == Life::Suspended
                ? Guard{} : blocked("close requires Active, Draining or Suspended");
        },
        [&](events::FinishScenario) -> Guard {
            return s.life == Life::Active && all_settled_normally(s, c) && quiescent(s)
                ? Guard{} : blocked("reference scenario has not finished all input and output work");
        },
        [&](events::ReportFault) -> Guard {
            if (!c.allow_faults) return blocked("fault injection is disabled for this reference scenario");
            if (s.stop_reason == StopReason::Fault) return blocked("a fault has already been reported");
            return s.life == Life::Active || s.life == Life::Draining || s.life == Life::Suspended || s.life == Life::Closing
                ? Guard{} : blocked("fault reporting is disabled in this lifecycle state");
        },
        [&](events::CompleteClose) -> Guard {
            return s.life == Life::Closing && quiescent(s) ? Guard{} : blocked("close requires complete quiescence");
        },
        [&](events::Quarantine) -> Guard {
            if (!c.allow_faults) return blocked("quarantine is disabled for this reference scenario");
            return (s.life == Life::Draining || s.life == Life::Closing) && !s.jobs.empty()
                ? Guard{} : blocked("quarantine requires draining/closing with unknown outstanding work");
        },
        [&](events::TerminalStutter) -> Guard {
            return terminal(s.life) ? Guard{ApplyStatus::Stuttered, "terminal TLA stutter; snapshot unchanged"}
                                    : blocked("terminal stutter requires Closed, Failed or Quarantined");
        }
    }, event);
}

void invalidate_outputs(State& s) noexcept {
    for (auto& chunk : s.chunk) if (live_chunk(chunk)) chunk = ChunkState::Cancelled;
    for (auto& slot : s.slot_state) if (slot != SlotState::Free) slot = SlotState::Retiring;
}

void erase_job(State& s, const Job& job) {
    const auto it = std::find(s.jobs.begin(), s.jobs.end(), job);
    s.jobs.erase(it); // The shared guard already established exact membership.
}

void reduce(Snapshot& next, RuntimeId runtime_id, const Event& event, std::vector<Effect>& effects_out) {
    State& s = next.state;
    const auto record = [&](ActionKind kind, Id id = 0, Detail detail = Detail::None) {
        next.event = {kind, id, detail};
    };
    const auto submit = [&](Stage stage, Id id, Id slot, Lease lease, Id cursor, ActionKind kind) {
        Job job{stage, id, s.epoch, slot, lease, s.life};
        s.jobs.push_back(job);
        s.dispatch_cursor = cursor;
        effects_out.emplace_back(effects::SubmitJob{JobToken{runtime_id, job}});
        record(kind, id);
    };
    const auto retire = [&](const JobToken& token) {
        erase_job(s, token.job);
        effects_out.emplace_back(effects::JobRetired{token});
    };
    const auto invalidate = [&](ActionKind cause) {
        const Epoch previous = s.epoch;
        ++s.epoch;
        s.phase = Phase::Listening;
        invalidate_outputs(s);
        effects_out.emplace_back(effects::CancelEpoch{previous, s.epoch, cause});
    };
    const auto close_body = [&](StopReason reason, ActionKind cause) {
        s.life = Life::Closing;
        s.stop_reason = reason;
        for (auto& input : s.input)
            if (input == InputState::Queued || input == InputState::Encoded) input = InputState::Aborted;
        invalidate(cause);
        record(cause);
    };

    std::visit(Overloaded{
        [&](events::InitSystem) {
            s.life = Life::Active; s.epoch = 1; record(ActionKind::InitSystem);
        },
        [&](events::AdmitInput) {
            ++s.admitted;
            append_media(s, s.admitted);
            s.input[media_index(s, s.admitted)] = InputState::Queued;
            record(ActionKind::AdmitInput, s.admitted);
        },
        [&](events::SealSpeech) {
            // Output-only identity: never advance the media/KV ledger for EOF.
            const Id id = s.admitted + 1, slot = first_free(s);
            append_media(s, id);
            const auto row = media_index(s, id);
            s.chunk[row] = ChunkState::Hidden;
            s.chunk_epoch[row] = s.epoch;
            s.slot_owner[index(slot)] = id;
            ++s.slot_lease[index(slot)];
            s.slot_state[index(slot)] = SlotState::Hidden;
            s.phase = Phase::Listening;
            record(ActionKind::SealSpeech, id);
        },
        [&](events::StartEncode) {
            const Id id = first_queued(s);
            s.input[media_index(s, id)] = InputState::Encoding;
            submit(Stage::Encode, id, 0, 0, 2, ActionKind::StartEncode);
        },
        [&](events::StartLlm) {
            const Id id = s.committed + 1;
            const Id slot = first_free(s);
            const Lease lease = s.slot_lease[index(slot)] + 1;
            s.input[media_index(s, id)] = InputState::LLM;
            s.slot_owner[index(slot)] = id;
            s.slot_lease[index(slot)] = lease;
            s.slot_state[index(slot)] = SlotState::LLM;
            submit(Stage::LLM, id, slot, lease, 3, ActionKind::StartLlm);
        },
        [&](events::StartTts) {
            const Id id = first_chunk(s, ChunkState::Hidden);
            const Id slot = owner_slot(s, id);
            s.chunk[media_index(s, id)] = ChunkState::TTS;
            s.slot_state[index(slot)] = SlotState::TTS;
            submit(Stage::TTS, id, slot, s.slot_lease[index(slot)], 4, ActionKind::StartTts);
        },
        [&](events::StartT2w) {
            const Id id = first_chunk(s, ChunkState::Tokens);
            const Id slot = owner_slot(s, id);
            s.chunk[media_index(s, id)] = ChunkState::T2W;
            s.slot_state[index(slot)] = SlotState::T2W;
            submit(Stage::T2W, id, slot, s.slot_lease[index(slot)], 1, ActionKind::StartT2w);
        },
        [&](const events::CompleteEncode& e) {
            retire(e.token);
            s.input[media_index(s, e.token.job.id)] = s.life == Life::Closing ? InputState::Aborted : InputState::Encoded;
            record(ActionKind::CompleteEncode, e.token.job.id);
        },
        [&](const events::CompleteLlm& e) {
            const Job& job = e.token.job;
            const bool live = s.life == Life::Active && job.epoch == s.epoch;
            const bool emit = live && e.decision != Decision::Listen;
            const bool closing = s.life == Life::Closing;
            const auto row = media_index(s, job.id);
            retire(e.token);
            s.input[row] = closing ? InputState::Aborted : InputState::Done;
            if (!closing) s.committed = job.id;
            s.chunk[row] = emit ? ChunkState::Hidden : ChunkState::None;
            s.chunk_epoch[row] = emit ? job.epoch : 0;
            s.slot_state[index(job.slot)] = emit ? SlotState::Hidden : SlotState::Retiring;
            if (live) s.phase = e.decision == Decision::Speak ? Phase::Speaking : Phase::Listening;
            record(ActionKind::CompleteLlm, job.id, e.decision == Decision::Speak ? Detail::Speak :
                   e.decision == Decision::Listen ? Detail::Listen : Detail::ListenWithTail);
        },
        [&](const events::CompleteTts& e) {
            const Job& job = e.token.job;
            const bool live = s.life == Life::Active && job.epoch == s.epoch;
            retire(e.token);
            s.chunk[media_index(s, job.id)] = live ? ChunkState::Tokens : ChunkState::Cancelled;
            s.slot_state[index(job.slot)] = live ? SlotState::Tokens : SlotState::Retiring;
            record(ActionKind::CompleteTts, job.id);
        },
        [&](const events::CompleteT2w& e) {
            const Job& job = e.token.job;
            const bool live = s.life == Life::Active && job.epoch == s.epoch;
            const bool ready = live && e.has_pcm;
            const auto row = media_index(s, job.id);
            retire(e.token);
            s.chunk[row] = !live ? ChunkState::Cancelled : ready ? ChunkState::Ready : ChunkState::Buffered;
            if (live && !ready) s.chunk_epoch[row] = 0;
            s.slot_state[index(job.slot)] = ready ? SlotState::Ready : SlotState::Retiring;
            record(ActionKind::CompleteT2w, job.id, e.has_pcm ? Detail::None : Detail::Buffered);
        },
        [&](events::PublishAudio e) {
            const Id slot = owner_slot(s, e.id);
            const auto row = media_index(s, e.id);
            s.chunk[row] = ChunkState::Queued;
            s.audio_q.push_back(e.id);
            s.slot_state[index(slot)] = SlotState::Retiring;
            if (!s.rolling) s.published.push_back({e.id, s.chunk_epoch[row], s.epoch});
            record(ActionKind::PublishAudio, e.id);
        },
        [&](events::ReclaimSlot e) {
            s.slot_state[index(e.slot)] = SlotState::Free;
            s.slot_owner[index(e.slot)] = 0;
            record(ActionKind::ReclaimSlot, e.slot);
        },
        [&](events::BeginRender) {
            const Id id = s.audio_q.front();
            const auto row = media_index(s, id);
            s.audio_q.erase(s.audio_q.begin());
            s.render_pending = id;
            if (s.chunk[row] != ChunkState::Cancelled) s.chunk[row] = ChunkState::RenderPending;
            record(ActionKind::BeginRender, id);
        },
        [&](events::CommitRender) {
            const Id id = s.render_pending;
            const auto row = media_index(s, id);
            const bool live = live_render(s, row);
            const Publication audio{id, s.chunk_epoch[row], s.epoch};
            s.render_pending = 0;
            s.chunk[row] = live ? ChunkState::Rendered : ChunkState::Cancelled;
            if (live) {
                if (s.rolling) s.rolling->last_rendered = id;
                else s.rendered.push_back(audio);
                effects_out.emplace_back(effects::AudioAccepted{audio});
            } else {
                effects_out.emplace_back(effects::AudioDropped{audio});
            }
            record(ActionKind::CommitRender, id, live ? Detail::Accept : Detail::Drop);
        },
        [&](events::UserInterrupt) {
            ++s.interrupts; invalidate(ActionKind::UserInterrupt); record(ActionKind::UserInterrupt);
        },
        [&](events::BeginSuspend) {
            s.life = Life::Draining; ++s.suspends;
            invalidate(ActionKind::BeginSuspend); record(ActionKind::BeginSuspend);
        },
        [&](events::CompleteSuspend) { s.life = Life::Suspended; record(ActionKind::CompleteSuspend); },
        [&](events::Resume) { s.life = Life::Active; record(ActionKind::Resume); },
        [&](events::RequestClose) { close_body(StopReason::Close, ActionKind::RequestClose); },
        [&](events::FinishScenario) { close_body(StopReason::Close, ActionKind::FinishScenario); },
        [&](events::ReportFault) { close_body(StopReason::Fault, ActionKind::ReportFault); },
        [&](events::CompleteClose) {
            s.life = s.stop_reason == StopReason::Fault ? Life::Failed : Life::Closed;
            record(ActionKind::CompleteClose);
        },
        [&](events::Quarantine) {
            s.life = Life::Quarantined; s.stop_reason = StopReason::Fault;
            for (auto& input : s.input)
                if (input != InputState::Absent && input != InputState::Done && input != InputState::Aborted)
                    input = InputState::Aborted;
            record(ActionKind::Quarantine);
        },
        [&](events::TerminalStutter) { /* Classified before reduction; never committed. */ }
    }, event);
}

inline bool known(Life v) noexcept { return v >= Life::Uninit && v <= Life::Quarantined; }
inline bool known(Phase v) noexcept { return v >= Phase::Listening && v <= Phase::Speaking; }
inline bool known(Stage v) noexcept { return v >= Stage::Encode && v <= Stage::T2W; }
inline bool known(InputState v) noexcept { return v >= InputState::Absent && v <= InputState::Aborted; }
inline bool known(ChunkState v) noexcept { return v >= ChunkState::None && v <= ChunkState::Buffered; }
inline bool known(SlotState v) noexcept { return v >= SlotState::Free && v <= SlotState::Retiring; }
inline bool known(StopReason v) noexcept { return v >= StopReason::None && v <= StopReason::Fault; }
inline bool known(ActionKind v) noexcept { return v >= ActionKind::Init && v <= ActionKind::SealSpeech; }
inline bool known(Detail v) noexcept { return v >= Detail::None && v <= Detail::Buffered; }

} // namespace

std::optional<ChunkState> State::chunk_for(Id id) const noexcept {
    const auto row = find_media(*this, id);
    if (!row || *row >= chunk.size()) return std::nullopt;
    return chunk[*row];
}

namespace {

ValidationResult validate_snapshot_impl(const Snapshot& snapshot, const Config& config, bool check_config) {
    ValidationResult result;
    const auto fail = [&](std::string_view invariant, std::string_view detail) {
        result.ok = false;
        result.violations.emplace_back(std::string(invariant) + ": " + std::string(detail));
    };
    if (check_config) {
        if (const auto problem = config_problem(config); !problem.empty()) {
            fail("Config", problem); return result;
        }
    }
    const State& s = snapshot.state;
    if (s.rolling.has_value() != config.rolling || s.input.size() != s.chunk.size() ||
        s.input.size() != s.chunk_epoch.size() ||
        s.input.size() != (s.rolling ? s.rolling->ids.size() : config.num_inputs) ||
        s.slot_state.size() != config.num_slots
        || s.slot_owner.size() != config.num_slots || s.slot_lease.size() != config.num_slots) {
        fail("TypeOK", "indexed vector domains do not match the ledger mode and capacities"); return result;
    }
    const Epoch bound = s.rolling ? std::numeric_limits<Epoch>::max() : 3 + config.interrupt_budget + config.suspend_budget;
    const Id input_limit = s.rolling ? kMaxRollingInput : config.num_inputs;
    if (!known(s.life) || !known(s.phase) || !known(s.stop_reason)
        || !known(snapshot.event.kind) || !known(snapshot.event.detail)) fail("TypeOK", "invalid enumeration value");
    if (s.epoch > bound || (!s.rolling && (s.interrupts > config.interrupt_budget || s.suspends > config.suspend_budget))
        || s.admitted > input_limit || s.committed > s.admitted
        || s.dispatch_cursor < 1 || s.dispatch_cursor > 4) fail("TypeOK", "scalar field is outside its model domain");
    if (!result.ok) return result;
    const Id media_limit = s.rolling ? s.admitted + 1 : config.num_inputs;
    const auto has_media = [&](Id id) {
        return id != 0 && id <= media_limit && find_media(s, id).has_value();
    };
    if (s.rolling) {
        const auto& ids = s.rolling->ids;
        if (std::adjacent_find(ids.begin(), ids.end(), std::greater_equal<Id>{}) != ids.end() ||
            (!ids.empty() && (ids.front() == 0 || ids.back() > media_limit))) {
            fail("TypeOK", "rolling media IDs must be strictly increasing in the admitted/EOF domain");
            return result;
        }
        const auto unfinished = std::upper_bound(ids.begin(), ids.end(), s.committed);
        const auto count = static_cast<Id>(std::upper_bound(unfinished, ids.end(), s.admitted) - unfinished);
        if (count != s.admitted - s.committed || count > config.input_capacity)
            fail("InputLedgerSafe", "rolling ledger is missing an uncommitted input or exceeds capacity");
        if (!ids.empty() && ids.back() > s.admitted && s.chunk.back() == ChunkState::None)
            fail("InputLedgerSafe", "the extra rolling row must be a sealed EOF identity");
        if (ids.size() > config.input_capacity + config.num_slots + config.audio_capacity + config.max_jobs + 2 ||
            !s.published.empty() || !s.rendered.empty())
            fail("InputLedgerSafe", "rolling media history exceeds the live reference budget");
        if (s.rolling->last_rendered > media_limit)
            fail("OrderedExactlyOnceRender", "render watermark is outside the ledger domain");
    }
    if (s.render_pending != 0 && !has_media(s.render_pending)) fail("TypeOK", "unknown pending render identity");
    for (std::size_t i = 0; i < s.input.size(); ++i)
        if (!known(s.input[i]) || !known(s.chunk[i]) || s.chunk_epoch[i] > bound)
            fail("TypeOK", "invalid input/chunk entry");
    for (std::size_t p = 0; p < s.slot_state.size(); ++p)
        if (!known(s.slot_state[p]) || (s.slot_owner[p] != 0 && !has_media(s.slot_owner[p])) ||
            (!s.rolling && s.slot_lease[p] > config.num_inputs))
            fail("TypeOK", "invalid slot entry");
    for (const Job& job : s.jobs)
        if (!known(job.stage) || !has_media(job.id) || job.epoch > bound
            || job.slot > config.num_slots || (!s.rolling && job.lease > config.num_inputs) || !known(job.gate))
            fail("TypeOK", "invalid job record");
    for (Id id : s.audio_q)
        if (!has_media(id)) fail("TypeOK", "audio queue ID outside input domain");
    const auto check_publications = [&](const std::vector<Publication>& records) {
        for (const Publication& item : records)
            if (!has_media(item.id) || item.produced_epoch > bound || item.accepted_epoch > bound)
                fail("TypeOK", "invalid publication record");
    };
    check_publications(s.published); check_publications(s.rendered);
    if (!result.ok) return result; // All following indexed accesses now have validated domains.

    for (std::size_t i = 0; i < s.input.size(); ++i) {
        const Id id = media_id(s, i);
        if ((id <= s.admitted) != (s.input[i] != InputState::Absent)
            || (id <= s.committed) != (s.input[i] == InputState::Done))
            fail("InputLedgerSafe", "admission/commit prefix disagrees with input states");
    }
    if (outstanding_count(s) > config.input_capacity) fail("InputLedgerSafe", "input capacity exceeded");
    for (Stage stage : {Stage::Encode, Stage::LLM, Stage::TTS, Stage::T2W})
        if (std::count_if(s.jobs.begin(), s.jobs.end(), [stage](const Job& j) { return j.stage == stage; }) > 1)
            fail("SingleContextOwner", "more than one writer owns a stateful stage");
    for (const Job& job : s.jobs)
        if (job.stage == Stage::LLM && job.id != s.committed + 1)
            fail("SingleContextOwner", "LLM job is not the next input in commit order");
    if (s.jobs.size() > config.max_jobs) fail("JobCapacitySafe", "device task capacity exceeded");
    for (const Job& job : s.jobs) {
        if (job.gate != Life::Active) fail("SubmissionGateSafe", "a job was not admitted while Active");
        if ((job.stage == Stage::Encode) != (job.slot == 0)) fail("StageOwnershipSafe", "Encode must be the only slotless stage");
        if (job.slot != 0 && (s.slot_state[index(job.slot)] == SlotState::Free
            || s.slot_owner[index(job.slot)] != job.id || s.slot_lease[index(job.slot)] != job.lease))
            fail("LeaseSafety", "outstanding job no longer owns its exact slot lease");
    }
    for (std::size_t a = 0; a < s.jobs.size(); ++a) {
        for (std::size_t b = a + 1; b < s.jobs.size(); ++b) {
            if (s.jobs[a] == s.jobs[b]) fail("TypeOK", "job set contains a duplicate representation");
            if (s.jobs[a].slot != 0 && s.jobs[a].slot == s.jobs[b].slot)
                fail("LeaseSafety", "two outstanding jobs alias one intermediate slot");
        }
    }
    for (std::size_t p = 0; p < s.slot_state.size(); ++p) {
        if ((s.slot_state[p] == SlotState::Free) != (s.slot_owner[p] == 0))
            fail("LeaseSafety", "Free state and zero owner disagree");
        for (std::size_t q = p + 1; q < s.slot_state.size(); ++q)
            if (s.slot_owner[p] != 0 && s.slot_owner[p] == s.slot_owner[q])
                fail("LeaseSafety", "one input owns multiple intermediate slots");
    }
    for (std::size_t i = 0; i < s.chunk.size(); ++i) {
        const Id id = media_id(s, i);
        if (s.chunk[i] == ChunkState::Buffered && (s.chunk_epoch[i] != 0 ||
            std::any_of(s.published.begin(), s.published.end(), [id](const Publication& p) { return p.id == id; })))
            fail("BufferedIsNotPublishable", "a no-PCM completion retained a publication identity");
        if (s.rolling && s.chunk[i] == ChunkState::Rendered && id > s.rolling->last_rendered)
            fail("OrderedExactlyOnceRender", "rendered record is beyond the watermark");
        if (!owns_slot(s.chunk[i])) continue;
        const Id slot = owner_slot(s, id);
        if (slot == 0 || s.slot_state[index(slot)] != corresponding_slot(s.chunk[i]))
            fail("StageOwnershipSafe", "intermediate chunk does not own its matching slot state");
    }
    if (s.audio_q.size() > config.audio_capacity) fail("AudioQueueSafe", "audio queue capacity exceeded");
    Id previous = 0;
    for (Id id : s.audio_q) {
        const auto row = media_index(s, id);
        if (s.chunk[row] != ChunkState::Queued && s.chunk[row] != ChunkState::Cancelled)
            fail("AudioQueueSafe", "queued audio has an incompatible chunk state");
        if (s.rolling && s.chunk[row] == ChunkState::Queued && s.chunk_epoch[row] != s.epoch)
            fail("NoStalePublication", "live queued audio has a stale epoch");
        if (id <= previous) fail("AudioQueueSafe", "queued audio IDs are not strictly ordered");
        if (s.render_pending != 0 && id <= s.render_pending)
            fail("AudioQueueSafe", "queued audio precedes the pending render");
        previous = id;
    }
    if (s.render_pending != 0) {
        const auto row = media_index(s, s.render_pending);
        if (s.chunk[row] != ChunkState::RenderPending && s.chunk[row] != ChunkState::Cancelled)
            fail("AudioQueueSafe", "pending render has an incompatible chunk state");
    }
    for (const Publication& item : s.published)
        if (item.produced_epoch != item.accepted_epoch) fail("NoStalePublication", "stale epoch was published");
    previous = 0;
    for (const Publication& item : s.rendered) {
        if (item.produced_epoch != item.accepted_epoch) fail("NoStaleRender", "stale epoch was rendered");
        if (item.id <= previous || s.chunk[media_index(s, item.id)] != ChunkState::Rendered)
            fail("OrderedExactlyOnceRender", "render history is duplicated, out of order, or inconsistent");
        previous = item.id;
    }
    if ((s.life == Life::Suspended || s.life == Life::Closed || s.life == Life::Failed) && !quiescent(s))
        fail("SuspendedAndStoppedSafe", "stopped lifecycle is not quiescent");
    if (terminal(s.life)) {
        for (std::size_t i = 0; i < s.input.size() && media_id(s, i) <= s.admitted; ++i)
            if (s.input[i] != InputState::Done && s.input[i] != InputState::Aborted)
                fail("TerminalInputsSettled", "an admitted input did not settle before terminal state");
    }
    return result;
}

} // namespace

ValidationResult validate_snapshot(const Snapshot& snapshot, const Config& config) {
    return validate_snapshot_impl(snapshot, config, true);
}

Runtime::Runtime(Config config)
    : config_(config), runtime_id_(0), owner_thread_(std::this_thread::get_id()) {
    if (const auto problem = config_problem(config); !problem.empty())
        throw std::invalid_argument(std::string(problem));
    const auto slots = static_cast<std::size_t>(config.num_slots);
    if (config.rolling) current_.state.rolling.emplace();
    else {
        const auto inputs = static_cast<std::size_t>(config.num_inputs);
        current_.state.input.assign(inputs, InputState::Absent);
        current_.state.chunk.assign(inputs, ChunkState::None);
        current_.state.chunk_epoch.assign(inputs, 0);
    }
    current_.state.slot_state.assign(slots, SlotState::Free);
    current_.state.slot_owner.assign(slots, 0);
    current_.state.slot_lease.assign(slots, 0);
    runtime_id_ = new_runtime_id();
    scratch_ = current_;
}

bool Runtime::on_owner_thread() const noexcept { return owner_thread_ == std::this_thread::get_id(); }

void Runtime::require_owner_thread() const {
    if (!on_owner_thread()) throw std::logic_error("Runtime state belongs to its constructing control thread");
}

const State& Runtime::state() const { require_owner_thread(); return current_.state; }

bool Runtime::can_apply(const Event& event) const {
    require_owner_thread();
    const ApplyStatus status = check_event(current_.state, config_, runtime_id_, event).status;
    return status == ApplyStatus::Applied || status == ApplyStatus::Stuttered;
}

Snapshot Runtime::snapshot() const { require_owner_thread(); return current_; }

ValidationResult Runtime::validate() const { require_owner_thread(); return validate_snapshot_impl(current_, config_, false); }

ApplyResult Runtime::apply(const Event& event) {
    if (!on_owner_thread()) return {ApplyStatus::WrongThread, "event must be posted to the owning control thread", {}};
    const Guard guard = check_event(current_.state, config_, runtime_id_, event);
    if (guard.status != ApplyStatus::Applied) return {guard.status, std::string(guard.message), {}};

    // All mutations and invariant diagnostics occur on private scratch_ (reusing vector capacities).
    // Commit is one noexcept swap and emits one TLA event.
    scratch_ = current_;
    ApplyResult result{ApplyStatus::Applied, {}, {}};
    reduce(scratch_, runtime_id_, event, result.effects);
    trim_media(scratch_.state);
    const ValidationResult validation = validate_snapshot_impl(scratch_, config_, false);
    if (!validation.ok)
        return {ApplyStatus::InvariantViolation, validation.violations.front(), {}};
    static_assert(std::is_nothrow_swappable_v<Snapshot>);
    using std::swap;
    swap(current_, scratch_);
    return result;
}

std::vector<Event> Runtime::enabled_events() const {
    require_owner_thread();
    const State& s = current_.state;
    static constexpr std::array<Event, 7> head_events{
        events::InitSystem{}, events::AdmitInput{}, events::SealSpeech{}, events::StartEncode{},
        events::StartLlm{}, events::StartTts{}, events::StartT2w{}
    };
    static constexpr std::array<Event, 12> tail_events{
        events::BeginRender{}, events::CommitRender{}, events::UserInterrupt{},
        events::BeginSuspend{}, events::CompleteSuspend{}, events::Resume{},
        events::RequestClose{}, events::FinishScenario{}, events::ReportFault{},
        events::CompleteClose{}, events::Quarantine{}, events::TerminalStutter{}
    };
    std::vector<Event> candidates;
    candidates.reserve(head_events.size() + s.jobs.size() * 3 + s.chunk.size() + config_.num_slots + tail_events.size());
    candidates.insert(candidates.end(), head_events.begin(), head_events.end());
    for (const Job& job : s.jobs) {
        const JobToken token{runtime_id_, job};
        switch (job.stage) {
            case Stage::Encode: candidates.emplace_back(events::CompleteEncode{token}); break;
            case Stage::LLM:
                candidates.emplace_back(events::CompleteLlm{token, Decision::Speak});
                candidates.emplace_back(events::CompleteLlm{token, Decision::Listen});
                candidates.emplace_back(events::CompleteLlm{token, Decision::ListenWithTail});
                break;
            case Stage::TTS: candidates.emplace_back(events::CompleteTts{token}); break;
            case Stage::T2W:
                candidates.emplace_back(events::CompleteT2w{token});
                candidates.emplace_back(events::CompleteT2w{token, false});
                break;
        }
    }
    for (std::size_t i = 0; i < s.chunk.size(); ++i) {
        if (s.chunk[i] == ChunkState::Ready) candidates.emplace_back(events::PublishAudio{media_id(s, i)});
    }
    for (Id slot = 1; slot <= config_.num_slots; ++slot) candidates.emplace_back(events::ReclaimSlot{slot});
    candidates.insert(candidates.end(), tail_events.begin(), tail_events.end());
    std::vector<Event> enabled;
    enabled.reserve(candidates.size());
    for (Event& event : candidates) {
        const ApplyStatus status = check_event(s, config_, runtime_id_, event).status;
        if (status == ApplyStatus::Applied || status == ApplyStatus::Stuttered)
            enabled.push_back(std::move(event));
    }
    return enabled;
}

} // namespace omni
