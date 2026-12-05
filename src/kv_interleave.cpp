#include "omni/kv_interleave.hpp"

#include <algorithm>
#include <stdexcept>

namespace omni {

bool KvWriterFence::submit() noexcept {
    if (job.active || recovery != KvRecovery::Ready) return false;
    job = {true, current_revision};
    return true;
}

void KvWriterFence::invalidate() noexcept {
    ++current_revision;
    recovery = KvRecovery::Recovering;
}

bool KvWriterFence::finish(bool eligible) {
    if (!job.active) throw std::logic_error("no KV writer to retire");
    const bool commit = eligible && recovery == KvRecovery::Ready && job.revision == current_revision;
    completion = Completion{commit, job.revision, current_revision, recovery};
    job.active = false;
    return commit;
}

void KvWriterFence::replayed() {
    if (!replayable()) throw std::logic_error("KV replay requires an invalidated, retired writer");
    recovery = KvRecovery::Ready;
}

bool PlaybackProgress::acknowledge(std::uint64_t frames) noexcept {
    if (!emitted_frames || frames < played_frames || frames > emitted_frames) return false;
    played_frames = static_cast<std::uint32_t>(frames);
    return true;
}

std::uint32_t PlaybackProgress::heard_prefix(std::uint32_t text_tokens) const noexcept {
    if (!emitted_frames) return 0;
    if (final && played_frames == emitted_frames) return text_tokens;
    // Until final, an ack of every *delivered* frame is not a full ack.
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        std::uint64_t(text_tokens) * played_frames / emitted_frames, text_tokens ? text_tokens - 1 : 0));
}

KvInterleave::KvInterleave(std::size_t capacity) : capacity(capacity) {
    if (capacity < 3) throw std::invalid_argument("KV needs space for the prefix and two events");
}

KvInterleave::Id KvInterleave::append(Kind kind, std::uint32_t extent) {
    events.push_back({kind, extent});
    ledger.push_back(events.size());
    return ledger.back();
}

KvInterleave::Id KvInterleave::accept_input() {
    if (scenario != Scenario::Open) return 0;
    const auto id = append(Kind::Input, 1);
    accepted_inputs.push_back(id);
    return id;
}

KvInterleave::Id KvInterleave::propose_output(std::uint32_t tokens) {
    if (scenario != Scenario::Open || fence.state() != KvRecovery::Ready || !tokens) return 0;
    return append(Kind::Output, tokens);
}

KvInterleave::Id KvInterleave::pending() const {
    const auto it = std::find_if(ledger.begin(), ledger.end(), [&](Id id) { return !event(id).applied; });
    return it == ledger.end() ? 0 : *it;
}

bool KvInterleave::submit_next() {
    if (scenario == Scenario::Closed || kv.size() >= capacity) return false;
    const auto next = pending();
    if (!next || !fence.submit()) return false;
    job_event = next;
    return true;
}

bool KvInterleave::finish_job() {
    if (!fence.writer().active) return false;
    auto& e = event(job_event);
    if (!fence.finish(!e.cancelled && !e.applied)) return false;
    e.applied = true;
    kv.push_back({job_event, e.extent});
    return true;
}

bool KvInterleave::acknowledge_output(Id id, std::uint32_t tokens) {
    if (scenario == Scenario::Closed || fence.state() != KvRecovery::Ready) return false;
    for (auto candidate : ledger) {
        auto& e = event(candidate);
        if (e.kind != Kind::Output || e.acknowledged()) continue;
        if (candidate != id || !e.applied || tokens < e.heard || tokens > e.extent) return false;
        e.heard = tokens;
        return true;
    }
    return false;
}

bool KvInterleave::interrupt() {
    if (scenario != Scenario::Open || fence.state() != KvRecovery::Ready) return false;
    bool changed = false;
    std::erase_if(ledger, [&](Id id) {
        auto& e = event(id);
        if (e.kind == Kind::Input || e.acknowledged()) return false;
        changed = true;
        if (e.heard) {
            e.extent = e.heard;
            return false;
        }
        e.cancelled = true;
        e.applied = false;
        return true;
    });
    if (changed) {
        ++interrupts;
        fence.invalidate();
    }
    return changed;
}

bool KvInterleave::prune_kv() {
    if (scenario == Scenario::Closed || fence.state() != KvRecovery::Ready || kv.size() <= 2 || !pending()) return false;
    event(kv[1].id).forgotten = true;
    fence.invalidate();
    return true;
}

std::vector<KvInterleave::Piece> KvInterleave::expected_kv() const {
    std::vector<Piece> result;
    result.reserve(1 + ledger.size());
    result.push_back({0, 1});
    for (auto id : ledger) {
        const auto& e = event(id);
        if (e.applied && !e.forgotten) result.push_back({id, e.extent});
    }
    return result;
}

std::optional<KvInterleave::Plan> KvInterleave::replay_plan() const {
    if (!fence.replayable()) return {};
    const auto expected = expected_kv();
    const auto [old, first] = std::mismatch(kv.begin(), kv.end(), expected.begin(), expected.end());
    return Plan{static_cast<std::size_t>(old - kv.begin()), {first, expected.end()}};
}

bool KvInterleave::replay() {
    const auto plan = replay_plan();
    if (!plan) return false;
    kv.resize(plan->rollback_index);
    kv.insert(kv.end(), plan->replay.begin(), plan->replay.end());
    fence.replayed();
    return true;
}

bool KvInterleave::close_input() {
    if (scenario != Scenario::Open) return false;
    scenario = Scenario::Closing;
    return true;
}

bool KvInterleave::complete_scenario() {
    if (scenario != Scenario::Closing || fence.state() != KvRecovery::Ready || fence.writer().active || pending() ||
        std::any_of(events.begin(), events.end(), [](const Event& e) {
            return e.kind == Kind::Output && !e.cancelled && !e.acknowledged();
        })) return false;
    scenario = Scenario::Closed;
    return true;
}

KvInterleave::Snapshot KvInterleave::snapshot() const {
    Snapshot state{ledger, accepted_inputs, {}, {}, {}, {}, job_event, interrupts};
    state.applied.reserve(events.size());
    for (Id id = 1; id <= events.size(); ++id) {
        const auto& e = event(id);
        if (e.acknowledged()) state.acknowledged_outputs.push_back(id);
        if (e.cancelled) state.cancelled_outputs.push_back(id);
        if (e.applied) state.applied.push_back(id);
        if (e.forgotten) state.forgotten.push_back(id);
    }
    return state;
}

std::vector<const char*> KvInterleave::invariant_violations() const {
    std::vector<const char*> violations;
    const auto check = [&](bool condition, const char* name) { if (!condition) violations.push_back(name); };
    std::vector<Id> canonical, inputs;
    bool output_states_disjoint = true;
    std::uint64_t forgotten = 0;
    for (Id id = 1; id <= events.size(); ++id) {
        const auto& e = event(id);
        if (!e.cancelled) canonical.push_back(id);
        if (e.cancelled && (e.kind != Kind::Output || e.acknowledged() || e.applied)) output_states_disjoint = false;
        forgotten += e.forgotten;
    }
    for (auto id : ledger) if (event(id).kind == Kind::Input) inputs.push_back(id);
    check(ledger == canonical && output_states_disjoint, "LedgerWellFormed");
    check(inputs == accepted_inputs, "AcceptedInputPreserved");
    check(!kv.empty() && kv.front() == Piece{0, 1} && std::all_of(kv.begin() + 1, kv.end(), [&](Piece e) {
        return e.id > 0 && e.id <= events.size();
    }), "SystemPrefixPreserved");
    check(kv.size() <= capacity, "KvCapacitySafe");
    if (fence.state() == KvRecovery::Ready) {
        check(kv == expected_kv(), "KvProjectionCorrect");
        check(std::none_of(kv.begin(), kv.end(), [&](Piece e) { return e.id && event(e.id).cancelled; }),
              "NoCancelledOutputInReadyKv");
    }
    if (const auto& c = fence.last_completion(); c && c->committed) {
        check(c->job_revision == c->observed_revision, "NoStaleJobCommit");
        check(c->observed_recovery == KvRecovery::Ready, "NoCommitDuringRecovery");
    }
    check(fence.revision() == interrupts + forgotten, "RevisionAccountsForInvalidation");
    return violations;
}

} // namespace omni
