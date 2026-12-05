#include "omni/kv_interleave.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::cerr << __LINE__ << ": " << #__VA_ARGS__ << '\n'; std::exit(1); \
} } while (false)

using omni::KvInterleave;
using omni::KvRecovery;
using omni::PlaybackProgress;
using Pieces = std::vector<KvInterleave::Piece>;

void invariants(const KvInterleave& ledger) {
    const auto errors = ledger.invariant_violations();
    for (auto* name : errors) std::cerr << "violated " << name << '\n';
    CHECK(errors.empty());
}

void apply_next(KvInterleave& ledger) {
    CHECK(ledger.submit_next());
    invariants(ledger);
    CHECK(!ledger.submit_next());
    CHECK(ledger.finish_job());
    invariants(ledger);
}

void interrupt_with_later_input_and_writer() {
    KvInterleave ledger(8);
    invariants(ledger);
    const auto first = ledger.accept_input(), unheard = ledger.propose_output(8);
    const auto later = ledger.accept_input(), in_flight = ledger.accept_input();
    apply_next(ledger);
    apply_next(ledger);
    apply_next(ledger);
    CHECK(ledger.submit_next());
    CHECK(ledger.interrupt());
    invariants(ledger);
    CHECK(ledger.projection() == Pieces{{0, 1}, {first, 1}, {unheard, 8}, {later, 1}});
    CHECK(!ledger.replay_plan() && !ledger.replay() && !ledger.submit_next());
    const auto during_recovery = ledger.accept_input();
    CHECK(!ledger.propose_output());
    CHECK(!ledger.finish_job());
    const auto& fence = ledger.writer_fence();
    CHECK(fence.last_completion()->observed_recovery == KvRecovery::Recovering);
    CHECK(fence.last_completion()->job_revision == 0 && fence.last_completion()->observed_revision == 1);
    invariants(ledger);
    const auto plan = ledger.replay_plan();
    CHECK(plan && plan->rollback_index == 2 && plan->replay == Pieces{{later, 1}});
    CHECK(ledger.replay());
    CHECK(ledger.projection() == Pieces{{0, 1}, {first, 1}, {later, 1}});
    apply_next(ledger);
    apply_next(ledger);
    CHECK(ledger.projection() == Pieces{{0, 1}, {first, 1}, {later, 1}, {in_flight, 1}, {during_recovery, 1}});
    CHECK(!ledger.acknowledge_output(unheard, 8));
    CHECK(ledger.close_input() && ledger.complete_scenario());
    invariants(ledger);
}

void acknowledgements_and_causal_prune() {
    KvInterleave ledger(6);
    const auto first = ledger.accept_input(), full = ledger.propose_output(6), partial = ledger.propose_output(9);
    const auto later = ledger.accept_input(), pending = ledger.propose_output(3);
    for (int i = 0; i < 4; ++i) apply_next(ledger);
    CHECK(!ledger.acknowledge_output(partial, 3)); // contiguous abstract playout
    CHECK(ledger.acknowledge_output(full, 6));
    CHECK(ledger.acknowledge_output(partial, 3));
    CHECK(!ledger.acknowledge_output(partial, 2) && !ledger.acknowledge_output(partial, 10));
    CHECK(ledger.submit_next());
    CHECK(ledger.prune_kv());
    invariants(ledger);
    CHECK(!ledger.replay() && !ledger.finish_job());
    const auto prune = ledger.replay_plan();
    CHECK(prune && prune->rollback_index == 1 && prune->replay == Pieces{{full, 6}, {partial, 9}, {later, 1}});
    CHECK(ledger.replay() && ledger.writer_fence().revision() == 1);
    apply_next(ledger);
    CHECK(ledger.projection() == Pieces{{0, 1}, {full, 6}, {partial, 9}, {later, 1}, {pending, 3}});
    CHECK(ledger.interrupt());
    invariants(ledger);
    const auto cut = ledger.replay_plan();
    CHECK(cut && cut->rollback_index == 2 && cut->replay == Pieces{{partial, 3}, {later, 1}});
    CHECK(ledger.replay() && ledger.writer_fence().revision() == 2);
    CHECK(ledger.projection() == Pieces{{0, 1}, {full, 6}, {partial, 3}, {later, 1}});
    CHECK(!ledger.interrupt() && !ledger.acknowledge_output(first, 1));
    invariants(ledger);
}

void interrupt_only_a_pending_output() {
    KvInterleave ledger(3);
    CHECK(ledger.propose_output());
    CHECK(ledger.submit_next() && ledger.interrupt() && !ledger.finish_job());
    const auto plan = ledger.replay_plan();
    CHECK(plan && plan->rollback_index == 1 && plan->replay.empty());
    CHECK(ledger.replay());
    invariants(ledger);
}

void frame_acknowledgement() {
    PlaybackProgress p;
    CHECK(!p.acknowledge(0) && p.heard_prefix(26) == 0);
    p.emitted_frames = 100;
    CHECK(p.acknowledge(38) && p.acknowledge(38) && p.heard_prefix(26) == 9);
    CHECK(!p.acknowledge(37) && !p.acknowledge(101));
    CHECK(p.acknowledge(100) && p.heard_prefix(26) == 25); // not yet final
    p.final = true;
    CHECK(p.heard_prefix(26) == 26);
    PlaybackProgress tiny{100, 1, true};
    CHECK(tiny.heard_prefix(26) == 0);
    PlaybackProgress large{std::numeric_limits<std::uint32_t>::max(), 0, true};
    CHECK(!large.acknowledge(std::numeric_limits<std::uint64_t>::max()));
    CHECK(large.acknowledge(large.emitted_frames - 1));
    CHECK(large.heard_prefix(large.emitted_frames) == large.emitted_frames - 1);
}

// Whole-event projections for the two existing KvInterleave TLC configs.
// Partial text-token extents refine the spec and are tested separately.
void export_trace(bool extended) {
    KvInterleave ledger(extended ? 4 : 3);
    const auto recovery = [](KvRecovery state) { return state == KvRecovery::Ready ? "Ready" : "Recovering"; };
    const auto list = [](const auto& ids, bool set = false) {
        std::cout << (set ? "{" : "<<");
        bool first = true;
        for (auto id : ids) {
            if (!first) std::cout << ',';
            first = false;
            std::cout << id;
        }
        std::cout << (set ? "}" : ">>");
    };
    bool init = true;
    const auto emit = [&](std::string_view action) {
        invariants(ledger);
        const auto s = ledger.snapshot();
        const auto& f = ledger.writer_fence();
        const auto c = f.last_completion();
        constexpr const char* scenarios[] = {"Open", "Closing", "Closed"};
        std::cout << (init ? "<<\n" : ",\n") << "[action |-> \"" << action << "\", state |-> ["
                  << "scenario |-> \"" << scenarios[static_cast<unsigned>(ledger.phase())] << "\""
                  << ", recovery |-> \"" << recovery(f.state()) << "\", ledger |-> ";
        init = false;
        list(s.ledger);
        std::cout << ", acceptedInputs |-> "; list(s.accepted_inputs);
        std::cout << ", acknowledgedOutputs |-> "; list(s.acknowledged_outputs, true);
        std::cout << ", cancelledOutputs |-> "; list(s.cancelled_outputs, true);
        std::cout << ", applied |-> "; list(s.applied, true);
        std::cout << ", forgotten |-> "; list(s.forgotten, true);
        std::vector<KvInterleave::Id> kv;
        for (auto piece : ledger.projection()) kv.push_back(piece.id);
        std::cout << ", kv |-> "; list(kv);
        std::cout << ", revision |-> " << f.revision() << ", interruptCount |-> " << s.interrupt_count
                  << ", job |-> [active |-> " << (f.writer().active ? "TRUE" : "FALSE")
                  << ", event |-> " << s.job_event << ", revision |-> " << f.writer().revision << "]"
                  << ", lastCompletion |-> [outcome |-> \"" << (c ? (c->committed ? "Committed" : "Discarded") : "None")
                  << "\", jobRevision |-> " << (c ? c->job_revision : 0)
                  << ", observedRevision |-> " << (c ? c->observed_revision : 0)
                  << ", observedRecovery |-> \"" << recovery(c ? c->observed_recovery : KvRecovery::Ready) << "\"]]]";
    };
    const auto submit = [&] { CHECK(ledger.submit_next()); emit("SubmitNext"); };
    const auto finish = [&](bool committed = true) { CHECK(ledger.finish_job() == committed); emit("FinishJob"); };
    const auto replay = [&] { CHECK(ledger.replay()); emit("Replay"); };
    emit("Init");
    CHECK(ledger.accept_input() == 1); emit("AcceptInput");
    CHECK(ledger.propose_output() == 2); emit("ProposeOutput");
    CHECK(ledger.accept_input() == 3); emit("AcceptInput");
    if (extended) { CHECK(ledger.accept_input() == 4); emit("AcceptInput"); }
    submit(); finish();
    submit(); finish();
    if (extended) submit();
    CHECK(ledger.prune_kv()); emit("PruneKv");
    if (extended) finish(false);
    replay();
    submit(); finish();
    if (extended) submit();
    CHECK(ledger.interrupt()); emit("Interrupt");
    if (extended) finish(false);
    replay();
    if (extended) { submit(); finish(); }
    CHECK(ledger.close_input()); emit("CloseInput");
    CHECK(ledger.complete_scenario()); emit("CompleteScenario");
    std::cout << "\n>>\n";
}

int main(int argc, char** argv) {
    if (argc != 1) {
        CHECK(argc == 3 && std::string_view(argv[1]) == "--trace");
        const std::string_view config(argv[2]);
        CHECK(config == "default" || config == "extended");
        export_trace(config == "extended");
        return 0;
    }
    interrupt_with_later_input_and_writer();
    acknowledgements_and_causal_prune();
    interrupt_only_a_pending_output();
    frame_acknowledgement();
    std::cout << "PASS KvInterleave: causal suffix plans, playback prefix, prune, writer fence and invariants\n";
}
