#include "omni/manual_backend.hpp"
#include "omni/runtime.hpp"
#include "pcm_ring.hpp"

#include <array>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace omni;
namespace ev = omni::events;

std::size_t checks = 0;
constexpr RuntimeId test_runtime = 41;

class TestFailure final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void check(bool condition, const char* expression, const char* file, int line) {
    ++checks;
    if (!condition) {
        std::ostringstream message;
        message << file << ':' << line << ": CHECK(" << expression << ") failed";
        throw TestFailure(message.str());
    }
}

// Always-on checks: Release/NDEBUG executes exactly the same test operations.
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __FILE__, __LINE__)

template <class Exception, class Function>
void expect_throws(Function&& function) {
    bool caught = false;
    try {
        std::forward<Function>(function)();
    } catch (const Exception&) {
        caught = true;
    }
    CHECK(caught);
}

JobToken token(Stage stage, Id id = 1, Epoch epoch = 1, Id slot = 1, Lease lease = 1) {
    return JobToken{test_runtime,
                    Job{stage, id, epoch, stage == Stage::Encode ? 0 : slot,
                        stage == Stage::Encode ? 0 : lease, Life::Active}};
}

void unchanged(const ManualBackend& backend, const std::vector<JobToken>& pending,
               std::size_t ready, Epoch epoch) {
    CHECK(backend.pending() == pending);
    CHECK(backend.ready_count() == ready);
    CHECK(backend.outstanding() == pending.size() + ready);
    CHECK(backend.observed_epoch() == epoch);
}

void constructor_and_empty_poll() {
    expect_throws<std::invalid_argument>([] { ManualBackend invalid(0, 1); });
    expect_throws<std::invalid_argument>([] { ManualBackend invalid(test_runtime, 0); });
    ManualBackend backend(test_runtime, 1);
    CHECK(backend.pending().empty());
    CHECK(backend.ready_count() == 0);
    CHECK(backend.outstanding() == 0);
    CHECK(backend.observed_epoch() == 0);
    CHECK(!backend.poll_completion().has_value());
    CHECK(!backend.complete(token(Stage::Encode)));
}

void cancellation_preserves_pending_and_ready_records() {
    ManualBackend backend(test_runtime, 3);
    const auto encode = token(Stage::Encode, 1);
    const auto llm = token(Stage::LLM, 2, 1, 1, 1);
    const auto tts = token(Stage::TTS, 3, 1, 2, 1);
    CHECK(backend.try_submit(encode) == SubmitStatus::Accepted);
    CHECK(backend.try_submit(llm) == SubmitStatus::Accepted);
    CHECK(backend.try_submit(tts) == SubmitStatus::Accepted);
    CHECK(backend.complete(llm, Decision::Speak));
    const auto pending = backend.pending();
    CHECK(pending.size() == 2);
    CHECK(backend.ready_count() == 1);
    backend.notify_cancel(7);
    unchanged(backend, pending, 1, 7);
    backend.notify_cancel(3); // Out-of-order notifications never move epoch backwards.
    unchanged(backend, pending, 1, 7);
    backend.notify_cancel(0);
    unchanged(backend, pending, 1, 7);
    CHECK(backend.complete(encode)); // Old work must still retire safely after cancellation.
    CHECK(backend.complete(tts));
    CHECK(backend.pending().empty());
    CHECK(backend.ready_count() == 3);
    CHECK(backend.outstanding() == 3);
    const auto first = backend.poll_completion();
    CHECK(first.has_value());
    CHECK(first->token == llm);
    CHECK(first->decision == Decision::Speak);
    const auto second = backend.poll_completion();
    CHECK(second.has_value());
    CHECK(second->token == encode);
    const auto third = backend.poll_completion();
    CHECK(third.has_value());
    CHECK(third->token == tts);
    CHECK(!backend.poll_completion().has_value());
    CHECK(backend.outstanding() == 0);
}

void cancellation_alone_is_not_a_completion() {
    ManualBackend backend(test_runtime, 1);
    const auto llm = token(Stage::LLM);
    CHECK(backend.try_submit(llm) == SubmitStatus::Accepted);
    backend.notify_cancel(2);
    CHECK(backend.pending().size() == 1);
    CHECK(backend.pending().front() == llm);
    CHECK(backend.ready_count() == 0);
    CHECK(!backend.poll_completion().has_value());
    CHECK(backend.try_submit(token(Stage::Encode, 2, 2)) == SubmitStatus::CapacityExceeded);
    CHECK(backend.complete(llm, Decision::Listen));
    CHECK(backend.pending().empty());
    CHECK(backend.ready_count() == 1);
}

void ready_completion_consumes_capacity_and_rejected_submit_is_retryable() {
    ManualBackend backend(test_runtime, 1);
    const auto first = token(Stage::Encode, 1);
    const auto retry = token(Stage::LLM, 2);
    CHECK(backend.try_submit(first) == SubmitStatus::Accepted);
    CHECK(backend.try_submit(retry) == SubmitStatus::CapacityExceeded);
    CHECK(backend.complete(first));
    CHECK(backend.pending().empty());
    CHECK(backend.ready_count() == 1);
    CHECK(backend.try_submit(retry) == SubmitStatus::CapacityExceeded);
    const auto completed = backend.poll_completion();
    CHECK(completed.has_value());
    CHECK(completed->token == first);
    CHECK(backend.outstanding() == 0);
    // A capacity rejection must not enter the lifetime deduplication history.
    CHECK(backend.try_submit(retry) == SubmitStatus::Accepted);
    CHECK(backend.pending().size() == 1);
    CHECK(backend.pending().front() == retry);
}

void same_token_is_rejected_after_its_entire_lifecycle() {
    ManualBackend backend(test_runtime, 2);
    const auto original = token(Stage::LLM);
    CHECK(backend.try_submit(original) == SubmitStatus::Accepted);
    CHECK(backend.try_submit(original) == SubmitStatus::Duplicate);
    CHECK(backend.pending().size() == 1);
    CHECK(backend.complete(original, Decision::Speak));
    CHECK(backend.try_submit(original) == SubmitStatus::Duplicate);
    CHECK(backend.ready_count() == 1);
    CHECK(!backend.complete(original, Decision::Speak));
    const auto completed = backend.poll_completion();
    CHECK(completed.has_value());
    CHECK(completed->token == original);
    CHECK(backend.outstanding() == 0);
    CHECK(backend.try_submit(original) == SubmitStatus::Duplicate);
    CHECK(!backend.complete(original));
    CHECK(!backend.poll_completion().has_value());
    CHECK(backend.outstanding() == 0);
    // A new generation/lease is a distinct capability, even with the same ID.
    const auto next_generation = token(Stage::LLM, 1, 2, 1, 2);
    CHECK(backend.try_submit(next_generation) == SubmitStatus::Accepted);
    CHECK(backend.complete(next_generation));
    const auto next = backend.poll_completion();
    CHECK(next.has_value());
    CHECK(next->token == next_generation);
    CHECK(backend.try_submit(next_generation) == SubmitStatus::Duplicate);
}

void foreign_and_structurally_invalid_submissions_do_not_mutate_queues() {
    ManualBackend backend(test_runtime, 2);
    const auto valid = token(Stage::Encode);
    CHECK(backend.try_submit(valid) == SubmitStatus::Accepted);
    const auto pending = backend.pending();
    auto foreign = token(Stage::LLM, 2);
    foreign.runtime_id += 1;
    CHECK(backend.try_submit(foreign) == SubmitStatus::WrongRuntime);
    unchanged(backend, pending, 0, 0);
    std::vector<JobToken> invalid;
    auto changed = token(Stage::LLM, 2);
    changed.job.stage = static_cast<Stage>(999); invalid.push_back(changed);
    changed = token(Stage::LLM, 2); changed.job.id = 0; invalid.push_back(changed);
    changed = token(Stage::LLM, 2); changed.job.epoch = 0; invalid.push_back(changed);
    changed = token(Stage::LLM, 2); changed.job.gate = Life::Closing; invalid.push_back(changed);
    changed = token(Stage::Encode, 2); changed.job.slot = 1; invalid.push_back(changed);
    changed = token(Stage::Encode, 2); changed.job.lease = 1; invalid.push_back(changed);
    for (const auto stage : {Stage::LLM, Stage::TTS, Stage::T2W}) {
        changed = token(stage, 2); changed.job.slot = 0; invalid.push_back(changed);
        changed = token(stage, 2); changed.job.lease = 0; invalid.push_back(changed);
    }
    for (const auto& item : invalid) {
        CHECK(backend.try_submit(item) == SubmitStatus::Invalid);
        unchanged(backend, pending, 0, 0);
    }
}

void completion_requires_full_identity_and_valid_decision() {
    ManualBackend backend(test_runtime, 2);
    const auto valid = token(Stage::LLM);
    CHECK(backend.try_submit(valid) == SubmitStatus::Accepted);
    const auto pending = backend.pending();
    std::vector<JobToken> invalid;
    auto changed = valid;
    changed.runtime_id += 1; invalid.push_back(changed);
    changed = valid; changed.job.id += 1; invalid.push_back(changed);
    changed = valid; changed.job.epoch += 1; invalid.push_back(changed);
    changed = valid; changed.job.slot += 1; invalid.push_back(changed);
    changed = valid; changed.job.lease += 1; invalid.push_back(changed);
    changed = valid; changed.job.gate = Life::Draining; invalid.push_back(changed);
    changed = valid; changed.job.stage = Stage::TTS; invalid.push_back(changed);
    for (const auto& item : invalid) {
        CHECK(!backend.complete(item, Decision::Speak));
        unchanged(backend, pending, 0, 0);
    }
    CHECK(!backend.complete(valid, static_cast<Decision>(999)));
    unchanged(backend, pending, 0, 0);
    CHECK(backend.complete(valid, Decision::Speak));
    const auto completed = backend.poll_completion();
    CHECK(completed.has_value());
    CHECK(completed->token == valid);
    CHECK(completed->decision == Decision::Speak);
    CHECK(!backend.complete(valid));
}

void completion_event_preserves_stage_identity_and_llm_decision() {
    const auto encode = token(Stage::Encode);
    const auto llm = token(Stage::LLM);
    const auto tts = token(Stage::TTS);
    const auto t2w = token(Stage::T2W);
    const auto encode_event = completion_event(BackendCompletion{encode, Decision::Listen});
    CHECK(std::holds_alternative<ev::CompleteEncode>(encode_event));
    CHECK(std::get<ev::CompleteEncode>(encode_event).token == encode);
    for (const auto decision : {Decision::Listen, Decision::Speak, Decision::ListenWithTail}) {
        const auto event = completion_event(BackendCompletion{llm, decision});
        CHECK(std::holds_alternative<ev::CompleteLlm>(event));
        CHECK(std::get<ev::CompleteLlm>(event).token == llm);
        CHECK(std::get<ev::CompleteLlm>(event).decision == decision);
    }
    const auto tts_event = completion_event(BackendCompletion{tts, Decision::Listen});
    CHECK(std::holds_alternative<ev::CompleteTts>(tts_event));
    CHECK(std::get<ev::CompleteTts>(tts_event).token == tts);
    const auto t2w_event = completion_event(BackendCompletion{t2w, Decision::Listen});
    CHECK(std::holds_alternative<ev::CompleteT2w>(t2w_event));
    CHECK(std::get<ev::CompleteT2w>(t2w_event).token == t2w);
    CHECK(std::get<ev::CompleteT2w>(t2w_event).has_pcm);
    CHECK(!std::get<ev::CompleteT2w>(completion_event(BackendCompletion{t2w, Decision::Listen, false})).has_pcm);
    auto bad = llm;
    bad.job.stage = static_cast<Stage>(999);
    expect_throws<std::invalid_argument>([&] { (void)completion_event(BackendCompletion{bad}); });
}

ApplyResult applied(Runtime& runtime, const Event& event) {
    auto result = runtime.apply(event);
    CHECK(result.applied());
    CHECK(runtime.validate().ok);
    return result;
}

JobToken submission(const ApplyResult& result) {
    CHECK(result.effects.size() == 1);
    CHECK(std::holds_alternative<effects::SubmitJob>(result.effects.front()));
    return std::get<effects::SubmitJob>(result.effects.front()).token;
}

void adapter_completion_reenters_the_owner_without_losing_cancelled_input() {
    Runtime runtime(Config{});
    ManualBackend backend(runtime.runtime_id(), 1);
    applied(runtime, ev::InitSystem{});
    applied(runtime, ev::AdmitInput{});
    const auto encode = submission(applied(runtime, ev::StartEncode{}));
    CHECK(backend.try_submit(encode) == SubmitStatus::Accepted);
    applied(runtime, ev::UserInterrupt{});
    backend.notify_cancel(runtime.snapshot().state.epoch);
    CHECK(backend.pending().size() == 1);
    CHECK(backend.complete(encode));
    const auto completed_encode = backend.poll_completion();
    CHECK(completed_encode.has_value());
    applied(runtime, completion_event(*completed_encode));
    CHECK(runtime.snapshot().state.input[0] == InputState::Encoded);
    CHECK(runtime.snapshot().state.jobs.empty());
    CHECK(backend.try_submit(encode) == SubmitStatus::Duplicate);
    const auto before_duplicate = runtime.snapshot();
    CHECK(runtime.apply(completion_event(*completed_encode)).status == ApplyStatus::Invalid);
    CHECK(runtime.snapshot() == before_duplicate);
    const auto llm = submission(applied(runtime, ev::StartLlm{}));
    CHECK(llm.job.epoch == 2);
    CHECK(backend.try_submit(llm) == SubmitStatus::Accepted);
    CHECK(backend.complete(llm, Decision::Listen));
    const auto completed_llm = backend.poll_completion();
    CHECK(completed_llm.has_value());
    applied(runtime, completion_event(*completed_llm));
    CHECK(runtime.snapshot().state.input[0] == InputState::Done);
    CHECK(runtime.snapshot().state.committed == 1);
    applied(runtime, ev::ReclaimSlot{1});
    applied(runtime, ev::RequestClose{});
    applied(runtime, ev::CompleteClose{});
    CHECK(runtime.snapshot().state.life == Life::Closed);
    CHECK(backend.outstanding() == 0);
    CHECK(backend.try_submit(llm) == SubmitStatus::Duplicate);
}

void playback_ring_keeps_new_epoch_after_wraparound() {
    staged::PcmRing<int> ring(5);
    CHECK(ring.push(std::array{1, 2, 3, 4}));
    std::array<int, 3> read{};
    CHECK(ring.pop(read) == 3);
    CHECK((read == std::array{1, 2, 3}));
    CHECK(ring.push(std::array{5, 6}));
    CHECK(!ring.push(std::array{7, 8, 9}));
    // Old samples are still in the ring when a fresh enqueue arrives.
    ring.discard();
    CHECK(ring.push(std::array{7, 8}));
    read.fill(0);
    CHECK(ring.pop(read) == 2);
    CHECK((read == std::array{7, 8, 0}));
    CHECK(ring.available() == 0);
    CHECK(ring.free() == 5);
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"constructor and empty poll", constructor_and_empty_poll},
        {"cancel preserves pending and ready records", cancellation_preserves_pending_and_ready_records},
        {"cancel is not completion", cancellation_alone_is_not_a_completion},
        {"ready consumes capacity and rejection remains retryable", ready_completion_consumes_capacity_and_rejected_submit_is_retryable},
        {"lifetime token replay is rejected", same_token_is_rejected_after_its_entire_lifecycle},
        {"foreign and invalid submits leave queues unchanged", foreign_and_structurally_invalid_submissions_do_not_mutate_queues},
        {"completion checks full token and decision", completion_requires_full_identity_and_valid_decision},
        {"completion event mapping", completion_event_preserves_stage_identity_and_llm_decision},
        {"adapter completion returns to runtime owner", adapter_completion_reenters_the_owner_without_losing_cancelled_input},
        {"playback ring discards only the old epoch across wraparound", playback_ring_keeps_new_epoch_after_wraparound},
    };
    std::size_t failures = 0;
    for (const auto& [name, test] : tests) {
        try {
            test();
            std::cout << "[PASS] " << name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
        } catch (...) {
            ++failures;
            std::cerr << "[FAIL] " << name << ": unknown exception\n";
        }
    }
    std::cout << (tests.size() - failures) << '/' << tests.size()
              << " adapter tests passed; " << checks << " always-on checks executed";
#ifdef NDEBUG
    std::cout << " (NDEBUG)";
#endif
    std::cout << '\n';
    return failures == 0 ? 0 : 1;
}
