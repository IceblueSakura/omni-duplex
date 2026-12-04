#include "omni/runtime.hpp"
#include "omni/trace.hpp"

#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace omni;
namespace ev = omni::events;

std::size_t checks = 0;

class TestFailure final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void check(bool condition, const char* expression, const char* file, int line) {
    ++checks;
    if (!condition) {
        std::ostringstream out;
        out << file << ':' << line << ": CHECK(" << expression << ") failed";
        throw TestFailure(out.str());
    }
}

// This always evaluates its operand, including in NDEBUG / Release builds.
// There are deliberately no C assert() calls, and no test uses side effects in
// a condition that disappears when assertions are disabled.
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

ApplyResult step(Runtime& runtime, const Event& event) {
    auto result = runtime.apply(event);
    if (!result.applied()) {
        throw TestFailure("expected Applied, got " + std::string(to_string(result.status))
                          + ": " + result.message);
    }
    CHECK(runtime.validate().ok);
    return result;
}

void reject(Runtime& runtime, const Event& event, ApplyStatus expected = ApplyStatus::Blocked) {
    const auto before = runtime.snapshot();
    const auto result = runtime.apply(event);
    if (result.status != expected) {
        throw TestFailure("expected " + std::string(to_string(expected)) + ", got "
                          + std::string(to_string(result.status)) + ": " + result.message);
    }
    CHECK(result.effects.empty());
    CHECK(runtime.snapshot() == before);
    CHECK(runtime.validate().ok);
}

template <class EffectType>
EffectType only_effect(const ApplyResult& result) {
    const EffectType* found = nullptr;
    for (const auto& effect : result.effects) {
        if (const auto* value = std::get_if<EffectType>(&effect)) {
            CHECK(found == nullptr);
            found = value;
        }
    }
    CHECK(found != nullptr);
    return *found;
}

Event start_event(Stage stage) {
    switch (stage) {
    case Stage::Encode: return ev::StartEncode{};
    case Stage::LLM: return ev::StartLlm{};
    case Stage::TTS: return ev::StartTts{};
    case Stage::T2W: return ev::StartT2w{};
    }
    throw TestFailure("invalid stage passed to test helper");
}

Event completion_event(const JobToken& token, Decision decision = Decision::Speak) {
    switch (token.job.stage) {
    case Stage::Encode: return ev::CompleteEncode{token};
    case Stage::LLM: return ev::CompleteLlm{token, decision};
    case Stage::TTS: return ev::CompleteTts{token};
    case Stage::T2W: return ev::CompleteT2w{token};
    }
    throw TestFailure("invalid stage passed to test helper");
}

JobToken start(Runtime& runtime, Stage stage) {
    const auto result = step(runtime, start_event(stage));
    const auto token = only_effect<effects::SubmitJob>(result).token;
    CHECK(token.runtime_id == runtime.runtime_id());
    CHECK(token.job.stage == stage);
    CHECK(token.job.gate == Life::Active);
    return token;
}

void complete(Runtime& runtime, const JobToken& token, Decision decision = Decision::Speak) {
    const auto result = step(runtime, completion_event(token, decision));
    CHECK(only_effect<effects::JobRetired>(result).token == token);
}

struct Pipeline {
    JobToken encode;
    JobToken llm;
    JobToken tts;
    JobToken t2w;
};

Pipeline hidden(Runtime& runtime) {
    Pipeline pipeline;
    step(runtime, ev::AdmitInput{});
    pipeline.encode = start(runtime, Stage::Encode);
    complete(runtime, pipeline.encode);
    pipeline.llm = start(runtime, Stage::LLM);
    complete(runtime, pipeline.llm, Decision::Speak);
    return pipeline;
}

Pipeline ready(Runtime& runtime) {
    auto pipeline = hidden(runtime);
    pipeline.tts = start(runtime, Stage::TTS);
    complete(runtime, pipeline.tts);
    pipeline.t2w = start(runtime, Stage::T2W);
    complete(runtime, pipeline.t2w);
    return pipeline;
}

void publish_and_reclaim(Runtime& runtime, const Pipeline& pipeline) {
    step(runtime, ev::PublishAudio{pipeline.llm.job.id});
    step(runtime, ev::ReclaimSlot{pipeline.llm.job.slot});
}

void close_empty(Runtime& runtime) {
    step(runtime, ev::RequestClose{});
    step(runtime, ev::CompleteClose{});
    CHECK(runtime.snapshot().state.life == Life::Closed);
}

void initial_and_terminal_lifecycle() {
    Runtime runtime(Config{});
    const auto initial = runtime.snapshot();
    CHECK(initial.state.life == Life::Uninit);
    CHECK(initial.state.epoch == 0);
    CHECK(initial.event.kind == ActionKind::Init);
    CHECK(initial.state.input.size() == 2);
    CHECK(initial.state.slot_state.size() == 1);
    reject(runtime, ev::AdmitInput{});
    reject(runtime, ev::StartEncode{});
    reject(runtime, ev::RequestClose{});
    reject(runtime, ev::CompleteClose{});
    step(runtime, ev::InitSystem{});
    CHECK(runtime.snapshot().state.epoch == 1);
    reject(runtime, ev::InitSystem{});
    close_empty(runtime);
    CHECK(runtime.snapshot().state.epoch == 2);
    reject(runtime, ev::AdmitInput{});
    reject(runtime, ev::Resume{});
    reject(runtime, ev::UserInterrupt{});
    reject(runtime, ev::RequestClose{});
    const auto before = runtime.snapshot();
    const auto result = runtime.apply(ev::TerminalStutter{});
    CHECK(result.status == ApplyStatus::Stuttered);
    CHECK(result.effects.empty());
    CHECK(runtime.snapshot() == before);
    const auto enabled = runtime.enabled_events();
    CHECK(enabled.size() == 1);
    CHECK(std::holds_alternative<ev::TerminalStutter>(enabled.front()));
}

void pipeline_identity_and_listen_completion() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    const auto pipeline = ready(runtime);
    CHECK(pipeline.encode.job.id == 1);
    CHECK(pipeline.encode.job.slot == 0);
    CHECK(pipeline.encode.job.lease == 0);
    for (const auto* token : {&pipeline.llm, &pipeline.tts, &pipeline.t2w}) {
        CHECK(token->job.id == pipeline.encode.job.id);
        CHECK(token->job.epoch == pipeline.encode.job.epoch);
        CHECK(token->job.slot == 1);
        CHECK(token->job.lease == 1);
    }
    CHECK(runtime.snapshot().state.input[0] == InputState::Done);
    CHECK(runtime.snapshot().state.committed == 1);
    CHECK(runtime.snapshot().state.chunk[0] == ChunkState::Ready);
    publish_and_reclaim(runtime, pipeline);
    step(runtime, ev::BeginRender{});
    CHECK(runtime.snapshot().state.render_pending == 1);
    const auto accepted = only_effect<effects::AudioAccepted>(step(runtime, ev::CommitRender{}));
    CHECK(accepted.audio.id == 1);
    CHECK(accepted.audio.produced_epoch == accepted.audio.accepted_epoch);
    CHECK(runtime.snapshot().event.detail == Detail::Accept);
    step(runtime, ev::AdmitInput{});
    const auto encode2 = start(runtime, Stage::Encode);
    CHECK(encode2.job.id == 2);
    complete(runtime, encode2);
    const auto llm2 = start(runtime, Stage::LLM);
    CHECK(llm2.job.id == 2);
    CHECK(llm2.job.lease == 2);
    complete(runtime, llm2, Decision::Listen);
    CHECK(runtime.snapshot().state.phase == Phase::Listening);
    CHECK(runtime.snapshot().state.chunk[1] == ChunkState::None);
    CHECK(runtime.snapshot().state.slot_state[0] == SlotState::Retiring);
    step(runtime, ev::ReclaimSlot{1});
    CHECK(runtime.snapshot().state.rendered.size() == 1);
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
    CHECK(runtime.snapshot().state.life == Life::Closed);
}

void input_and_job_capacity_do_not_drop_work() {
    Config config;
    config.num_inputs = 3;
    config.num_slots = 2;
    config.input_capacity = 2;
    config.max_jobs = 1;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    step(runtime, ev::AdmitInput{});
    reject(runtime, ev::AdmitInput{});
    CHECK(runtime.snapshot().state.admitted == 2);
    const auto encode = start(runtime, Stage::Encode);
    CHECK(encode.job.id == 1);
    reject(runtime, ev::StartEncode{});
    reject(runtime, ev::StartLlm{});
    complete(runtime, encode);
    // Encoded input is still outstanding; encoding alone does not release credit.
    reject(runtime, ev::AdmitInput{});
    // With cursor 2, LLM 1 wins over the queued Encode 2.
    reject(runtime, ev::StartEncode{});
    const auto llm = start(runtime, Stage::LLM);
    reject(runtime, ev::StartEncode{}); // MAX_JOBS is already occupied.
    complete(runtime, llm, Decision::Listen);
    step(runtime, ev::AdmitInput{});
    CHECK(runtime.snapshot().state.admitted == 3);
    const auto encode2 = start(runtime, Stage::Encode);
    CHECK(encode2.job.id == 2); // Frame 3 cannot overtake frame 2.
    complete(runtime, encode2);
    CHECK(runtime.snapshot().state.input[2] == InputState::Queued);
}

void round_robin_selects_ready_stages() {
    Config config;
    config.num_slots = 2;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    const auto first = hidden(runtime);
    step(runtime, ev::AdmitInput{});
    CHECK(runtime.snapshot().state.dispatch_cursor == 3);
    reject(runtime, ev::StartEncode{}); // TTS 1 is closer to cursor 3.
    const auto tts1 = start(runtime, Stage::TTS);
    const auto encode2 = start(runtime, Stage::Encode);
    CHECK(runtime.snapshot().state.jobs.size() == 2);
    CHECK(tts1.job.id == first.llm.job.id);
    CHECK(encode2.job.id == 2);
    complete(runtime, tts1);
    complete(runtime, encode2);
    CHECK(runtime.snapshot().state.dispatch_cursor == 2);
    reject(runtime, ev::StartT2w{}); // LLM 2 wins over T2W 1 this round.
    const auto llm2 = start(runtime, Stage::LLM);
    const auto t2w1 = start(runtime, Stage::T2W);
    CHECK(llm2.job.id == 2);
    CHECK(t2w1.job.id == 1);
    CHECK(runtime.snapshot().state.jobs.size() == 2);
    complete(runtime, llm2, Decision::Listen);
    complete(runtime, t2w1);
}

void publication_order_and_bounded_audio_queue() {
    Config config;
    config.num_slots = 2;
    config.audio_capacity = 1;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    const auto first = ready(runtime);
    const auto second = ready(runtime);
    CHECK(first.llm.job.slot != second.llm.job.slot);
    reject(runtime, ev::PublishAudio{2}); // Earlier ready output is not published yet.
    publish_and_reclaim(runtime, first);
    reject(runtime, ev::PublishAudio{2}); // Queue credit is exhausted.
    CHECK(runtime.snapshot().state.chunk[1] == ChunkState::Ready);
    CHECK(runtime.snapshot().state.audio_q.size() == 1);
    CHECK(runtime.snapshot().state.audio_q[0] == 1);
    step(runtime, ev::BeginRender{});
    publish_and_reclaim(runtime, second);
    CHECK(runtime.snapshot().state.render_pending == 1);
    CHECK(runtime.snapshot().state.audio_q[0] == 2);
    reject(runtime, ev::BeginRender{}); // A dequeue cannot overwrite pending render 1.
    step(runtime, ev::CommitRender{});
    step(runtime, ev::BeginRender{});
    step(runtime, ev::CommitRender{});
    const auto state = runtime.snapshot().state;
    CHECK(state.rendered.size() == 2);
    CHECK(state.rendered[0].id == 1);
    CHECK(state.rendered[1].id == 2);
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void interrupt_keeps_inflight_leases_until_tts_or_t2w_finishes() {
    for (const auto interrupted_stage : {Stage::TTS, Stage::T2W}) {
        Runtime runtime(Config{});
        step(runtime, ev::InitSystem{});
        auto pipeline = hidden(runtime);
        pipeline.tts = start(runtime, Stage::TTS);
        auto inflight = pipeline.tts;
        if (interrupted_stage == Stage::T2W) {
            complete(runtime, pipeline.tts);
            pipeline.t2w = start(runtime, Stage::T2W);
            inflight = pipeline.t2w;
        }
        const auto cancelled = only_effect<effects::CancelEpoch>(step(runtime, ev::UserInterrupt{}));
        CHECK(cancelled.old_epoch == 1);
        CHECK(cancelled.new_epoch == 2);
        CHECK(runtime.snapshot().state.jobs.size() == 1);
        CHECK(runtime.snapshot().state.jobs[0] == inflight.job);
        CHECK(runtime.snapshot().state.chunk[0] == ChunkState::Cancelled);
        CHECK(runtime.snapshot().state.slot_state[0] == SlotState::Retiring);
        reject(runtime, ev::ReclaimSlot{1});
        reject(runtime, ev::PublishAudio{1});
        complete(runtime, inflight);
        CHECK(runtime.snapshot().state.chunk[0] == ChunkState::Cancelled);
        CHECK(runtime.snapshot().state.audio_q.empty());
        reject(runtime, completion_event(inflight), ApplyStatus::Invalid);
        step(runtime, ev::ReclaimSlot{1});
        CHECK(runtime.snapshot().state.slot_owner[0] == 0);
        close_empty(runtime);
    }
}

void interrupt_between_dequeue_and_commit_drops_audio() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    const auto pipeline = ready(runtime);
    publish_and_reclaim(runtime, pipeline);
    step(runtime, ev::BeginRender{});
    CHECK(runtime.snapshot().state.render_pending == 1);
    step(runtime, ev::UserInterrupt{});
    const auto dropped = only_effect<effects::AudioDropped>(step(runtime, ev::CommitRender{}));
    CHECK(dropped.audio.id == 1);
    CHECK(dropped.audio.produced_epoch == 1);
    CHECK(dropped.audio.accepted_epoch == 2);
    CHECK(runtime.snapshot().event.detail == Detail::Drop);
    CHECK(runtime.snapshot().state.rendered.empty());
    CHECK(runtime.snapshot().state.chunk[0] == ChunkState::Cancelled);
    reject(runtime, ev::CommitRender{});
    close_empty(runtime);
}

void interrupt_llm_preserves_accepted_input_order() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    const auto encode1 = start(runtime, Stage::Encode);
    complete(runtime, encode1);
    const auto llm1 = start(runtime, Stage::LLM);
    step(runtime, ev::AdmitInput{});
    step(runtime, ev::UserInterrupt{});
    CHECK(runtime.snapshot().state.input[0] == InputState::LLM);
    CHECK(runtime.snapshot().state.input[1] == InputState::Queued);
    reject(runtime, ev::ReclaimSlot{1});
    complete(runtime, llm1, Decision::Speak); // Retires old-epoch output, settles input 1.
    CHECK(runtime.snapshot().state.input[0] == InputState::Done);
    CHECK(runtime.snapshot().state.committed == 1);
    CHECK(runtime.snapshot().state.phase == Phase::Listening);
    CHECK(runtime.snapshot().state.chunk[0] == ChunkState::None);
    step(runtime, ev::ReclaimSlot{1});
    const auto encode2 = start(runtime, Stage::Encode);
    CHECK(encode2.job.id == 2);
    CHECK(encode2.job.epoch == 2);
    complete(runtime, encode2);
    const auto llm2 = start(runtime, Stage::LLM);
    CHECK(llm2.job.id == 2);
    complete(runtime, llm2, Decision::Listen);
    step(runtime, ev::ReclaimSlot{1});
    CHECK(runtime.snapshot().state.committed == 2);
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void wrong_duplicate_and_foreign_completions_are_transactional() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    const auto token = start(runtime, Stage::Encode);
    std::vector<JobToken> corrupt;
    auto changed = token;
    changed.runtime_id += 1000; corrupt.push_back(changed);
    changed = token; changed.job.id = 2; corrupt.push_back(changed);
    changed = token; changed.job.epoch += 1; corrupt.push_back(changed);
    changed = token; changed.job.slot = 1; corrupt.push_back(changed);
    changed = token; changed.job.lease = 1; corrupt.push_back(changed);
    changed = token; changed.job.gate = Life::Closing; corrupt.push_back(changed);
    changed = token; changed.job.stage = Stage::LLM; corrupt.push_back(changed);
    for (const auto& invalid : corrupt) {
        reject(runtime, ev::CompleteEncode{invalid}, ApplyStatus::Invalid);
    }
    reject(runtime, ev::CompleteTts{token}, ApplyStatus::Invalid);
    Runtime other(Config{});
    step(other, ev::InitSystem{});
    step(other, ev::AdmitInput{});
    const auto other_token = start(other, Stage::Encode);
    CHECK(token.job == other_token.job);
    CHECK(token.runtime_id != other_token.runtime_id);
    reject(other, ev::CompleteEncode{token}, ApplyStatus::Invalid);
    complete(other, other_token);
    complete(runtime, token);
    reject(runtime, ev::CompleteEncode{token}, ApplyStatus::Invalid);
    const auto llm = start(runtime, Stage::LLM);
    reject(runtime, ev::CompleteLlm{llm, static_cast<Decision>(999)}, ApplyStatus::Invalid);
    complete(runtime, llm, Decision::Listen);
}

void slot_reuse_cannot_accept_old_lease_completion() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    const auto first = ready(runtime);
    publish_and_reclaim(runtime, first);
    step(runtime, ev::AdmitInput{});
    const auto encode2 = start(runtime, Stage::Encode);
    complete(runtime, encode2);
    const auto llm2 = start(runtime, Stage::LLM);
    CHECK(llm2.job.slot == first.llm.job.slot);
    CHECK(llm2.job.lease == first.llm.job.lease + 1);
    reject(runtime, ev::CompleteT2w{first.t2w}, ApplyStatus::Invalid);
    auto old_lease = llm2;
    old_lease.job.lease = first.llm.job.lease;
    reject(runtime, ev::CompleteLlm{old_lease, Decision::Speak}, ApplyStatus::Invalid);
    CHECK(runtime.snapshot().state.slot_owner[0] == 2);
    CHECK(runtime.snapshot().state.slot_state[0] == SlotState::LLM);
    CHECK(runtime.snapshot().state.jobs[0] == llm2.job);
    complete(runtime, llm2, Decision::Listen);
    step(runtime, ev::ReclaimSlot{1});
    step(runtime, ev::BeginRender{});
    step(runtime, ev::CommitRender{}); // PCM is independently owned after slot reuse.
    CHECK(runtime.snapshot().state.rendered[0].id == 1);
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void suspend_waits_for_jobs_and_render_then_resumes_input() {
    Config config;
    config.suspend_budget = 1;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    const auto first = ready(runtime);
    publish_and_reclaim(runtime, first);
    step(runtime, ev::BeginRender{});
    step(runtime, ev::AdmitInput{});
    const auto encode2 = start(runtime, Stage::Encode);
    step(runtime, ev::BeginSuspend{});
    CHECK(runtime.snapshot().state.life == Life::Draining);
    reject(runtime, ev::CompleteSuspend{});
    reject(runtime, ev::AdmitInput{});
    reject(runtime, ev::StartLlm{});
    complete(runtime, encode2);
    CHECK(runtime.snapshot().state.input[1] == InputState::Encoded);
    reject(runtime, ev::CompleteSuspend{}); // Render dequeue is still outstanding.
    CHECK(only_effect<effects::AudioDropped>(step(runtime, ev::CommitRender{})).audio.id == 1);
    step(runtime, ev::CompleteSuspend{});
    CHECK(runtime.snapshot().state.life == Life::Suspended);
    reject(runtime, ev::StartLlm{});
    step(runtime, ev::Resume{});
    CHECK(runtime.snapshot().state.epoch == 2);
    reject(runtime, ev::BeginSuspend{}); // Test-scenario suspend budget is exhausted.
    const auto llm2 = start(runtime, Stage::LLM);
    CHECK(llm2.job.id == 2);
    CHECK(llm2.job.epoch == 2);
    complete(runtime, llm2, Decision::Listen);
    step(runtime, ev::ReclaimSlot{1});
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void close_aborts_queued_and_inflight_inputs_without_commit(bool rolling) {
    Config config;
    config.num_inputs = 3;
    config.input_capacity = 3;
    config.rolling = rolling;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    step(runtime, ev::AdmitInput{});
    step(runtime, ev::AdmitInput{});
    const auto encode1 = start(runtime, Stage::Encode);
    complete(runtime, encode1);
    const auto llm1 = start(runtime, Stage::LLM);
    const auto encode2 = start(runtime, Stage::Encode);
    step(runtime, ev::RequestClose{});
    CHECK(runtime.snapshot().state.input[2] == InputState::Aborted);
    CHECK(runtime.snapshot().state.jobs.size() == 2);
    reject(runtime, ev::CompleteClose{});
    reject(runtime, ev::StartEncode{});
    complete(runtime, encode2);
    complete(runtime, llm1, Decision::Speak);
    CHECK(runtime.snapshot().state.committed == 0);
    for (const auto state : runtime.snapshot().state.input) CHECK(state == InputState::Aborted);
    reject(runtime, ev::CompleteClose{}); // Retiring lease has not been reclaimed.
    step(runtime, ev::ReclaimSlot{1});
    step(runtime, ev::CompleteClose{});
    CHECK(runtime.snapshot().state.life == Life::Closed);
    CHECK(runtime.snapshot().state.published.empty());
}

void fault_escalates_close_and_waits_for_completion() {
    Runtime disabled(Config{});
    step(disabled, ev::InitSystem{});
    reject(disabled, ev::ReportFault{});
    Config config;
    config.allow_faults = true;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    const auto encode = start(runtime, Stage::Encode);
    step(runtime, ev::RequestClose{});
    CHECK(runtime.snapshot().state.epoch == 2);
    step(runtime, ev::ReportFault{});
    CHECK(runtime.snapshot().state.epoch == 3);
    CHECK(runtime.snapshot().state.stop_reason == StopReason::Fault);
    reject(runtime, ev::ReportFault{});
    reject(runtime, ev::CompleteClose{});
    complete(runtime, encode);
    CHECK(runtime.snapshot().state.input[0] == InputState::Aborted);
    step(runtime, ev::CompleteClose{});
    CHECK(runtime.snapshot().state.life == Life::Failed);
    CHECK(runtime.snapshot().state.jobs.empty());
}

void quarantine_retains_unknown_job_and_lease(bool rolling) {
    Config config;
    config.allow_faults = true;
    config.suspend_budget = 1;
    config.rolling = rolling;
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    const auto encode = start(runtime, Stage::Encode);
    complete(runtime, encode);
    const auto llm = start(runtime, Stage::LLM);
    step(runtime, ev::BeginSuspend{});
    step(runtime, ev::Quarantine{});
    CHECK(runtime.snapshot().state.life == Life::Quarantined);
    CHECK(runtime.snapshot().state.input[0] == InputState::Aborted);
    CHECK(runtime.snapshot().state.jobs.size() == 1);
    CHECK(runtime.snapshot().state.jobs[0] == llm.job);
    CHECK(runtime.snapshot().state.slot_owner[0] == llm.job.id);
    CHECK(runtime.snapshot().state.slot_lease[0] == llm.job.lease);
    reject(runtime, ev::CompleteLlm{llm, Decision::Speak});
    reject(runtime, ev::ReclaimSlot{1});
    reject(runtime, ev::Resume{});
    reject(runtime, ev::RequestClose{});
    reject(runtime, ev::CompleteSuspend{});
    reject(runtime, ev::CompleteClose{});
    const auto before = runtime.snapshot();
    CHECK(runtime.apply(ev::TerminalStutter{}).status == ApplyStatus::Stuttered);
    CHECK(runtime.snapshot() == before);
}

void rolling_reclaims_sparse_listens_but_drains_old_render_and_encode() {
    const Config config{.num_inputs = 0, .input_capacity = 1, .rolling = true};
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    const auto first = ready(runtime);
    publish_and_reclaim(runtime, first);
    step(runtime, ev::BeginRender{}); // PCM owns its row without a matching slot.

    constexpr Id last_listen = 701;
    for (Id id = 2; id <= last_listen; ++id) {
        step(runtime, ev::AdmitInput{});
        complete(runtime, start(runtime, Stage::Encode));
        const auto llm = start(runtime, Stage::LLM);
        CHECK(llm.job.id == id);
        CHECK(llm.job.lease == id);
        complete(runtime, llm, Decision::Listen);
        CHECK(runtime.snapshot().state.chunk_for(id) == ChunkState::None); // Retiring slot still holds it.
        step(runtime, ev::ReclaimSlot{1});
        const auto s = runtime.snapshot().state;
        CHECK(s.committed == id);
        CHECK((s.rolling->ids == std::vector<Id>{1}));
        CHECK(!s.chunk_for(id));
    }
    reject(runtime, ev::CompleteT2w{first.t2w}, ApplyStatus::Invalid);
    reject(runtime, ev::PublishAudio{last_listen});
    auto corrupt = runtime.snapshot();
    corrupt.state.render_pending = last_listen;
    CHECK(!validate_snapshot(corrupt, config).ok);

    step(runtime, ev::AdmitInput{});
    const auto pending = start(runtime, Stage::Encode);
    step(runtime, ev::BeginSuspend{});
    reject(runtime, ev::CompleteSuspend{});
    reject(runtime, ev::AdmitInput{});
    complete(runtime, pending);
    reject(runtime, ev::CompleteSuspend{});
    const auto dropped = only_effect<effects::AudioDropped>(step(runtime, ev::CommitRender{})).audio;
    CHECK(dropped.id == 1 && dropped.produced_epoch == 1 && dropped.accepted_epoch == 2);
    CHECK(!runtime.snapshot().state.chunk_for(1));
    step(runtime, ev::CompleteSuspend{});
    step(runtime, ev::Resume{});
    const auto resumed = start(runtime, Stage::LLM);
    CHECK(resumed.job.id == pending.job.id && resumed.job.epoch == 2);
    complete(runtime, resumed, Decision::Listen);
    step(runtime, ev::ReclaimSlot{1});
    CHECK(runtime.snapshot().state.rolling->ids.empty());
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void rolling_tracks_only_render_watermark_and_output_only_tail() {
    const Config config{.num_inputs = 0, .rolling = true};
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    for (Id id = 1; id <= 128; ++id) {
        publish_and_reclaim(runtime, ready(runtime));
        step(runtime, ev::BeginRender{});
        const auto rendered = only_effect<effects::AudioAccepted>(step(runtime, ev::CommitRender{})).audio;
        CHECK(rendered.id == id);
        const auto s = runtime.snapshot().state;
        CHECK(s.rolling->last_rendered == id);
        CHECK(s.rolling->ids.empty());
        CHECK(s.published.empty() && s.rendered.empty());
    }

    step(runtime, ev::SealSpeech{});
    complete(runtime, start(runtime, Stage::TTS));
    complete(runtime, start(runtime, Stage::T2W));
    step(runtime, ev::PublishAudio{129});
    step(runtime, ev::ReclaimSlot{1});
    step(runtime, ev::BeginRender{});
    CHECK(only_effect<effects::AudioAccepted>(step(runtime, ev::CommitRender{})).audio.id == 129);
    const auto s = runtime.snapshot().state;
    CHECK(s.admitted == 128 && s.committed == 128);
    CHECK((s.rolling->ids == std::vector<Id>{129}));
    CHECK(s.input[0] == InputState::Absent);
    reject(runtime, ev::AdmitInput{});
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void rolling_has_no_reference_disturbance_budgets_or_tlc_serialization() {
    const Config config{.num_inputs = 0, .interrupt_budget = 0, .suspend_budget = 0, .rolling = true};
    Runtime runtime(config);
    step(runtime, ev::InitSystem{});
    for (Id i = 0; i < 75; ++i) {
        step(runtime, ev::UserInterrupt{});
        step(runtime, ev::BeginSuspend{});
        step(runtime, ev::CompleteSuspend{});
        step(runtime, ev::Resume{});
    }
    const auto active = runtime.snapshot();
    CHECK(active.state.interrupts == 75 && active.state.suspends == 75 && active.state.epoch == 151);
    CHECK(active.state.rolling->ids.empty());
    std::ostringstream out;
    expect_throws<std::invalid_argument>([&] { write_snapshot(out, active); });
    expect_throws<std::invalid_argument>([&] { write_model_config(out, config); });
    CHECK(out.str().empty());
    close_empty(runtime);
}

void invalid_config_is_rejected_before_allocation() {
    using Member = Id Config::*;
    for (Member member : {&Config::num_inputs, &Config::num_slots, &Config::input_capacity,
                          &Config::audio_capacity, &Config::max_jobs}) {
        Config config;
        config.*member = 0;
        expect_throws<std::invalid_argument>([&] { Runtime runtime(config); });
        config.*member = static_cast<Id>(std::numeric_limits<std::int32_t>::max()) + 1;
        expect_throws<std::invalid_argument>([&] { Runtime runtime(config); });
    }
    Config config;
    config.interrupt_budget = static_cast<Id>(std::numeric_limits<std::int32_t>::max());
    expect_throws<std::invalid_argument>([&] { Runtime runtime(config); });
    config.interrupt_budget = std::numeric_limits<Id>::max();
    expect_throws<std::invalid_argument>([&] { Runtime runtime(config); });
    config.interrupt_budget = 0;
    config.suspend_budget = 0;
    Runtime allowed(config);
    step(allowed, ev::InitSystem{});
    reject(allowed, ev::UserInterrupt{});
    reject(allowed, ev::BeginSuspend{});
    close_empty(allowed);
}

void nonowner_operations_reject_without_reading_mutable_state() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    const auto before = runtime.snapshot();
    ApplyResult result;
    bool snapshot_rejected = false;
    bool enabled_rejected = false;
    bool validate_rejected = false;
    std::exception_ptr unexpected;
    std::thread worker([&] {
        try {
            result = runtime.apply(ev::AdmitInput{});
            try { (void)runtime.snapshot(); } catch (const std::logic_error&) { snapshot_rejected = true; }
            try { (void)runtime.enabled_events(); } catch (const std::logic_error&) { enabled_rejected = true; }
            try { (void)runtime.validate(); } catch (const std::logic_error&) { validate_rejected = true; }
        } catch (...) {
            unexpected = std::current_exception();
        }
    });
    worker.join();
    if (unexpected) std::rethrow_exception(unexpected);
    CHECK(result.status == ApplyStatus::WrongThread);
    CHECK(result.effects.empty());
    CHECK(snapshot_rejected);
    CHECK(enabled_rejected);
    CHECK(validate_rejected);
    CHECK(runtime.snapshot() == before);
    step(runtime, ev::AdmitInput{}); // The owner still works after rejected callbacks.
}

void snapshot_validator_handles_malformed_shapes_and_early_free() {
    Config config;
    Runtime runtime(config);
    const auto initial = runtime.snapshot();
    CHECK(validate_snapshot(initial, config).ok);
    auto bad = initial;
    bad.state.input.clear();
    CHECK(!validate_snapshot(bad, config).ok);
    bad = initial;
    bad.state.slot_owner.clear();
    CHECK(!validate_snapshot(bad, config).ok);
    step(runtime, ev::InitSystem{});
    step(runtime, ev::AdmitInput{});
    const auto encode = start(runtime, Stage::Encode);
    complete(runtime, encode);
    const auto llm = start(runtime, Stage::LLM);
    bad = runtime.snapshot();
    bad.state.slot_state[0] = SlotState::Free;
    bad.state.slot_owner[0] = 0;
    CHECK(!validate_snapshot(bad, config).ok); // A live GPU reader cannot be hidden by freeing its slot.
    bad = runtime.snapshot();
    bad.state.jobs[0].gate = Life::Closing;
    CHECK(!validate_snapshot(bad, config).ok);
    CHECK(runtime.snapshot().state.jobs[0] == llm.job); // Validation must be read-only.
}

void natural_listen_finishes_buffered_speech_without_cancelling_epoch() {
    Runtime runtime(Config{});
    step(runtime, ev::InitSystem{});
    (void)hidden(runtime);
    complete(runtime, start(runtime, Stage::TTS));
    const auto buffered = start(runtime, Stage::T2W);
    CHECK(only_effect<effects::JobRetired>(step(runtime, ev::CompleteT2w{buffered, false})).token == buffered);
    CHECK(runtime.snapshot().state.chunk[0] == ChunkState::Buffered);
    CHECK(runtime.snapshot().state.chunk_epoch[0] == 0);
    reject(runtime, ev::PublishAudio{1});
    step(runtime, ev::ReclaimSlot{buffered.job.slot});

    step(runtime, ev::AdmitInput{});
    complete(runtime, start(runtime, Stage::Encode));
    const auto closing_llm = start(runtime, Stage::LLM);
    CHECK(closing_llm.job.lease > buffered.job.lease);
    complete(runtime, closing_llm, Decision::ListenWithTail);
    CHECK(runtime.snapshot().state.phase == Phase::Listening);
    CHECK(runtime.snapshot().state.epoch == buffered.job.epoch);
    complete(runtime, start(runtime, Stage::TTS));
    complete(runtime, start(runtime, Stage::T2W));
    step(runtime, ev::PublishAudio{2});
    step(runtime, ev::ReclaimSlot{closing_llm.job.slot});
    step(runtime, ev::BeginRender{});
    const auto tail = only_effect<effects::AudioAccepted>(step(runtime, ev::CommitRender{})).audio;
    CHECK(tail.id == 2);
    CHECK(tail.accepted_epoch == buffered.job.epoch);
    step(runtime, ev::FinishScenario{});
    step(runtime, ev::CompleteClose{});
}

void eof_tail_is_output_only_and_cannot_be_readmitted() {
    for (bool cancel : {false, true}) {
        Runtime runtime(Config{});
        step(runtime, ev::InitSystem{});
        reject(runtime, ev::SealSpeech{});
        const auto p = ready(runtime);
        reject(runtime, ev::SealSpeech{});
        publish_and_reclaim(runtime, p);
        step(runtime, ev::BeginRender{});
        reject(runtime, ev::SealSpeech{});
        step(runtime, ev::CommitRender{});
        step(runtime, ev::SealSpeech{});
        const auto state = runtime.snapshot().state;
        CHECK(state.admitted == 1 && state.committed == 1 && state.input[1] == InputState::Absent);
        CHECK(state.slot_lease[0] > p.llm.job.lease && state.epoch == p.llm.job.epoch);
        reject(runtime, ev::SealSpeech{});
        reject(runtime, ev::AdmitInput{});
        reject(runtime, ev::FinishScenario{});
        const auto tts = start(runtime, Stage::TTS);
        CHECK(tts.job.id == 2);
        complete(runtime, tts);
        const auto t2w = start(runtime, Stage::T2W);
        if (cancel) step(runtime, ev::UserInterrupt{});
        step(runtime, ev::CompleteT2w{t2w, false});
        step(runtime, ev::ReclaimSlot{1});
        reject(runtime, ev::PublishAudio{2});
        reject(runtime, ev::AdmitInput{});
        reject(runtime, ev::SealSpeech{});
        step(runtime, ev::FinishScenario{});
        step(runtime, ev::CompleteClose{});
    }
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"initial and terminal lifecycle", initial_and_terminal_lifecycle},
        {"pipeline identity and listen completion", pipeline_identity_and_listen_completion},
        {"natural listen flushes buffered speech in the original epoch", natural_listen_finishes_buffered_speech_without_cancelling_epoch},
        {"EOF tail is not input and seals admission even after cancellation", eof_tail_is_output_only_and_cannot_be_readmitted},
        {"input and job backpressure", input_and_job_capacity_do_not_drop_work},
        {"round robin ready-stage competition", round_robin_selects_ready_stages},
        {"ordered publication and bounded audio", publication_order_and_bounded_audio_queue},
        {"interrupt holds TTS and T2W leases", interrupt_keeps_inflight_leases_until_tts_or_t2w_finishes},
        {"interrupt after render dequeue", interrupt_between_dequeue_and_commit_drops_audio},
        {"LLM interruption preserves input order", interrupt_llm_preserves_accepted_input_order},
        {"invalid duplicate and foreign completions", wrong_duplicate_and_foreign_completions_are_transactional},
        {"slot reuse rejects an old lease", slot_reuse_cannot_accept_old_lease_completion},
        {"suspend drains and resumes accepted input", suspend_waits_for_jobs_and_render_then_resumes_input},
        {"close settles queued and in-flight input", [] { close_aborts_queued_and_inflight_inputs_without_commit(false); }},
        {"rolling close settles queued and in-flight input", [] { close_aborts_queued_and_inflight_inputs_without_commit(true); }},
        {"fault escalation waits for completion", fault_escalates_close_and_waits_for_completion},
        {"quarantine retains unknown device work", [] { quarantine_retains_unknown_job_and_lease(false); }},
        {"rolling quarantine retains unknown device work", [] { quarantine_retains_unknown_job_and_lease(true); }},
        {"rolling ledger retains old render across sparse gaps and suspend", rolling_reclaims_sparse_listens_but_drains_old_render_and_encode},
        {"rolling render watermark and EOF without full history", rolling_tracks_only_render_watermark_and_output_only_tail},
        {"rolling disturbances are not finite TLC budgets", rolling_has_no_reference_disturbance_budgets_or_tlc_serialization},
        {"invalid config checked before allocation", invalid_config_is_rejected_before_allocation},
        {"nonowner operations reject transactionally", nonowner_operations_reject_without_reading_mutable_state},
        {"validator rejects malformed shapes and early free", snapshot_validator_handles_malformed_shapes_and_early_free},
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
              << " tests passed; " << checks << " always-on checks executed";
#ifdef NDEBUG
    std::cout << " (NDEBUG)";
#endif
    std::cout << '\n';
    return failures == 0 ? 0 : 1;
}
