#include "omni/manual_backend.hpp"
#include "omni/trace.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace {
using namespace omni;

bool terminal(Life life) {
    return life == Life::Closed || life == Life::Failed || life == Life::Quarantined;
}

bool starts_job(const Event& event) {
    return std::holds_alternative<events::StartEncode>(event)
        || std::holds_alternative<events::StartLlm>(event)
        || std::holds_alternative<events::StartTts>(event)
        || std::holds_alternative<events::StartT2w>(event);
}

class Driver {
public:
    Driver(Config config, std::ostream& trace, Decision decision, bool reverse)
        : runtime_(config), backend_(runtime_.runtime_id(), static_cast<std::size_t>(config.max_jobs)),
          trace_(trace), decision_(decision), reverse_(reverse) {
        write_snapshot(trace_, runtime_.snapshot());
    }

    Snapshot snapshot() const { return runtime_.snapshot(); }
    std::size_t steps() const { return steps_; }
    std::size_t backend_outstanding() const { return backend_.outstanding(); }
    std::size_t accepted_audio() const { return accepted_audio_; }
    std::size_t dropped_audio() const { return dropped_audio_; }

    bool has_job(Stage stage) const {
        return std::any_of(backend_.pending().begin(), backend_.pending().end(),
                           [&](const auto& token) { return token.job.stage == stage; });
    }

    bool attempt(const Event& event) {
        const auto result = runtime_.apply(event);
        if (result.status == ApplyStatus::Blocked || result.status == ApplyStatus::Stuttered) return false;
        if (!result.applied()) {
            throw std::runtime_error("protocol event failed: " + std::string(to_string(result.status))
                                     + ": " + result.message);
        }
        ++steps_;
        write_snapshot(trace_, runtime_.snapshot());
        for (const auto& effect : result.effects) {
            std::visit([&](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, effects::SubmitJob>) {
                    if (backend_.try_submit(value.token) != SubmitStatus::Accepted) {
                        throw std::runtime_error("manual backend rejected a committed SubmitJob effect");
                    }
                } else if constexpr (std::is_same_v<T, effects::CancelEpoch>) {
                    backend_.notify_cancel(value.new_epoch);
                } else if constexpr (std::is_same_v<T, effects::AudioAccepted>) {
                    ++accepted_audio_;
                } else if constexpr (std::is_same_v<T, effects::AudioDropped>) {
                    ++dropped_audio_;
                }
            }, effect);
        }
        return true;
    }

    void require(const Event& event) {
        if (!attempt(event)) throw std::runtime_error("expected protocol action is blocked");
    }

    // Scheduling is deliberately explicit. enabled_events is used to choose
    // start events only; it never fabricates a completion. Completion evidence
    // is supplied by the manually controlled backend below.
    bool pump() {
        const auto state = runtime_.snapshot().state;
        if (terminal(state.life)) return false;
        if (state.life == Life::Uninit) return attempt(events::InitSystem{});
        if (state.life == Life::Suspended) return attempt(events::Resume{});
        if (state.life == Life::Draining && attempt(events::CompleteSuspend{})) return true;
        if (state.life == Life::Closing && attempt(events::CompleteClose{})) return true;
        if (state.render_pending != 0 && attempt(events::CommitRender{})) return true;
        if (!state.audio_q.empty() && attempt(events::BeginRender{})) return true;
        for (Id f = 1; f <= runtime_.config().num_inputs; ++f) {
            if (state.chunk[static_cast<std::size_t>(f - 1)] == ChunkState::Ready
                && attempt(events::PublishAudio{f})) return true;
        }
        for (Id slot = 1; slot <= runtime_.config().num_slots; ++slot) {
            if (state.slot_state[static_cast<std::size_t>(slot - 1)] == SlotState::Retiring
                && attempt(events::ReclaimSlot{slot})) return true;
        }
        if (attempt(events::AdmitInput{})) return true;
        for (const auto& event : runtime_.enabled_events()) {
            if (starts_job(event)) return attempt(event);
        }
        if (!backend_.pending().empty()) {
            const auto token = reverse_ ? backend_.pending().back() : backend_.pending().front();
            if (!backend_.complete(token, decision_)) throw std::runtime_error("manual completion failed");
            const auto completion = backend_.poll_completion();
            if (!completion) throw std::runtime_error("manual backend lost a completion");
            require(completion_event(*completion));
            return true;
        }
        if (attempt(events::FinishScenario{})) return true;
        throw std::runtime_error("driver cannot progress although the scenario is not terminal");
    }

    void until(const std::function<bool(const Driver&)>& predicate) {
        for (std::size_t n = 0; n < 500; ++n) {
            if (predicate(*this)) return;
            if (!pump()) throw std::runtime_error("scenario ended before reaching requested checkpoint");
        }
        throw std::runtime_error("driver step budget exhausted");
    }

    void finish() {
        until([](const Driver& driver) { return terminal(driver.snapshot().state.life); });
        if (snapshot().state.life != Life::Quarantined && backend_.outstanding() != 0) {
            throw std::runtime_error("normal terminal state still has backend references");
        }
    }

private:
    Runtime runtime_;
    ManualBackend backend_;
    std::ostream& trace_;
    Decision decision_;
    bool reverse_;
    std::size_t steps_ = 0;
    std::size_t accepted_audio_ = 0;
    std::size_t dropped_audio_ = 0;
};

void usage() {
    std::cout << "Usage: omni_runtime_demo --scenario NAME --trace PATH [--config PATH]\n"
                 "Scenarios: normal, normal_reverse, listen, interrupt_tts, interrupt_t2w,\n"
                 "           interrupt_render, suspend, close_in_flight, fault, quarantine, slot_reuse\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string scenario = "normal";
        std::filesystem::path trace_path;
        std::filesystem::path config_path;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--help") { usage(); return 0; }
            if (i + 1 >= argc) throw std::invalid_argument("missing option value");
            if (arg == "--scenario") scenario = argv[++i];
            else if (arg == "--trace") trace_path = argv[++i];
            else if (arg == "--config") config_path = argv[++i];
            else throw std::invalid_argument("unknown option: " + std::string(arg));
        }
        const std::vector<std::string> known = {"normal", "normal_reverse", "listen", "interrupt_tts",
            "interrupt_t2w", "interrupt_render", "suspend", "close_in_flight", "fault", "quarantine", "slot_reuse"};
        if (std::find(known.begin(), known.end(), scenario) == known.end()) {
            throw std::invalid_argument("unknown scenario: " + scenario);
        }
        if (trace_path.empty()) throw std::invalid_argument("--trace is required");
        if (config_path.empty()) { config_path = trace_path; config_path.replace_extension(".cfg"); }
        if (std::filesystem::absolute(trace_path).lexically_normal()
            == std::filesystem::absolute(config_path).lexically_normal()) {
            throw std::invalid_argument("trace and config must have different paths");
        }
        if (!trace_path.parent_path().empty()) std::filesystem::create_directories(trace_path.parent_path());
        if (!config_path.parent_path().empty()) std::filesystem::create_directories(config_path.parent_path());
        std::ofstream trace(trace_path, std::ios::binary | std::ios::trunc);
        std::ofstream config_file(config_path, std::ios::binary | std::ios::trunc);
        if (!trace || !config_file) throw std::runtime_error("cannot open trace/config output");
        Config config;
        config.num_slots = scenario == "slot_reuse" ? 1 : 2;
        config.suspend_budget = 1;
        config.allow_faults = true;
        write_model_config(config_file, config);
        config_file.close();
        if (!config_file) throw std::runtime_error("cannot finish config output");

        Driver driver(config, trace, scenario == "listen" ? Decision::Listen : Decision::Speak,
                      scenario == "normal_reverse");
        if (scenario == "interrupt_tts" || scenario == "interrupt_t2w") {
            const Stage stage = scenario == "interrupt_tts" ? Stage::TTS : Stage::T2W;
            driver.until([&](const Driver& d) { return d.has_job(stage); });
            driver.require(events::UserInterrupt{});
        } else if (scenario == "interrupt_render") {
            driver.until([](const Driver& d) { return d.snapshot().state.render_pending != 0; });
            driver.require(events::UserInterrupt{});
        } else if (scenario == "suspend") {
            driver.until([](const Driver& d) { return d.backend_outstanding() > 0; });
            driver.require(events::BeginSuspend{});
        } else if (scenario == "close_in_flight") {
            driver.until([](const Driver& d) { return d.has_job(Stage::LLM); });
            driver.require(events::RequestClose{});
        } else if (scenario == "fault") {
            driver.until([](const Driver& d) { return d.has_job(Stage::TTS); });
            driver.require(events::ReportFault{});
        } else if (scenario == "quarantine") {
            driver.until([](const Driver& d) { return d.has_job(Stage::TTS); });
            driver.require(events::BeginSuspend{});
            driver.require(events::Quarantine{});
        }
        driver.finish();
        trace.flush();
        if (!trace) throw std::runtime_error("cannot finish trace output");
        const auto final = driver.snapshot().state;
        std::cout << "{\"scenario\":\"" << scenario << "\",\"transitions\":" << driver.steps()
                  << ",\"life\":\"" << to_string(final.life) << "\",\"admitted\":" << final.admitted
                  << ",\"committed\":" << final.committed << ",\"accepted_audio\":" << driver.accepted_audio()
                  << ",\"dropped_audio\":" << driver.dropped_audio()
                  << ",\"backend_outstanding\":" << driver.backend_outstanding() << "}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}
