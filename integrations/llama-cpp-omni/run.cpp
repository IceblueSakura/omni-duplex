#include "engine.hpp"
#include "audio_device.hpp"
#include "session_wire.hpp"

#include "omni/backend.hpp"
#include "omni/trace.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#if defined(__APPLE__)
#include <unistd.h>
#endif

#ifdef OMNI_SESSION_FIXTURE
namespace omni::staged { void configure_fixture(const std::filesystem::path&); }
#endif

namespace {
namespace fs = std::filesystem;
using namespace omni;
using namespace omni::staged;
using namespace std::chrono_literals;

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> interrupt_requested{};
std::atomic<bool> stop_requested{};
void request_interrupt(int) { interrupt_requested.store(true, std::memory_order_relaxed); }
void request_stop(int) { stop_requested.store(true, std::memory_order_relaxed); }

enum class Interrupt { None, T2W, Render };

struct Options {
    fs::path model;
    fs::path reference;
    fs::path debug_record_dir;
    std::vector<FileUnit> inputs;
    Interrupt interrupt = Interrupt::None;
    int startup_listen = 3;
    int gpu_layers = 99;
    std::string vocoder_device = "gpu:0";
    bool streaming = false;
    bool overlap_encode = false;
    bool rolling_ledger = false;
    bool play = false;
    int mic_units = 0;
    SlidingWindow window;
};

constexpr auto help = R"(Usage: omni_audio_run --model LLM.gguf --reference VOICE.wav (--input CHUNK.wav | --mic N) [options]

Process audio units in order; repeat --input for successive WAV chunks.
No recording files are created by default.

  --debug-record-dir DIR  Create a new directory with runtime.ndjson, runtime.cfg
                          and accepted reply.wav. --output is a P0 compatibility alias.
  --rolling-ledger        Use the production ledger even when recording; omit TLC files.
  --startup-listen N       Initial forced Listen units (default: 3)
  --image FRAME.png       Attach one still image to the preceding --input (overview only)
  --force-listen          Force the preceding file unit to Listen without sampling
  --kv-high-water N       Enable turn-based KV sliding; also set --kv-low-water N.
                          Default for non-recorded runs: context size minus 256
                          tokens, then trim by at least 512 tokens.
  --stream                Preserve speech state across file inputs
  --overlap-encode        Experimental: admit one next unit during CPU vocoder compute
  --session ID            First option only: supervised process, NDJSON commands/events.
                          Requires --debug-record-dir for WAV delivery. File inputs wait for next.
  --mic N                 Capture up to N one-second units and play replies on macOS
  --play                  Play accepted file-input replies on the default macOS output
  --interrupt t2w|render   Interrupt the first reply before observing T2W completion
                           or between audio dequeue and commit, respectively
  --gpu-layers N           LLM/TTS GPU layers (default: 99)
  --vocoder-device DEVICE  Native Token2Wav device (default: gpu:0)
  --help                   Print this help

While a macOS live run is active, send SIGUSR1 to the printed PID to interrupt
unplayed speech. Ctrl-C stops capture after the current admitted input; use headphones.

Examples:
  omni_audio_run --model /models/MiniCPM-o-4_5-Q4_K_M.gguf --reference voice.wav --input question.wav --input silence.wav --startup-listen 0 --debug-record-dir run
  omni_audio_run --model /models/MiniCPM-o-4_5-Q4_K_M.gguf --reference voice.wav --mic 15
)";

int nonnegative(std::string_view value, std::string_view flag) {
    int result = -1;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || result < 0) {
        throw std::invalid_argument(std::string(flag) + " requires a nonnegative integer");
    }
    return result;
}

Options parse(int argc, char** argv, int first) {
    Options options;
    for (int i = first; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--stream") { options.streaming = true; continue; }
        if (flag == "--overlap-encode") { options.overlap_encode = true; continue; }
        if (flag == "--rolling-ledger") { options.rolling_ledger = true; continue; }
        if (flag == "--play") { options.play = true; continue; }
        if (flag == "--force-listen") {
            if (options.inputs.empty()) throw std::invalid_argument("--force-listen requires a preceding --input");
            options.inputs.back().flags.force_listen = true;
            continue;
        }
        if (i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("--")) {
            throw std::invalid_argument("missing value for " + std::string(flag));
        }
        const std::string_view value = argv[++i];
        if (flag == "--model") options.model = value;
        else if (flag == "--reference") options.reference = value;
        else if (flag == "--debug-record-dir" || flag == "--output") {
            if (value.empty() || !options.debug_record_dir.empty())
                throw std::invalid_argument("provide exactly one nonempty debug recording directory");
            options.debug_record_dir = value;
        }
        else if (flag == "--input") options.inputs.push_back({.wav = std::string(value)});
        else if (flag == "--image") {
            if (value.empty() || options.inputs.empty() || !options.inputs.back().image.empty())
                throw std::invalid_argument("--image requires one preceding --input without an image");
            options.inputs.back().image = value;
        }
        else if (flag == "--mic") {
            options.mic_units = nonnegative(value, flag);
            if (options.mic_units == 0) throw std::invalid_argument("--mic requires at least one one-second unit");
            options.play = options.streaming = true;
        }
        else if (flag == "--startup-listen") options.startup_listen = nonnegative(value, flag);
        else if (flag == "--kv-high-water" || flag == "--kv-low-water") {
            const auto tokens = nonnegative(value, flag);
            if (tokens == 0) throw std::invalid_argument("KV watermarks must be positive");
            (flag == "--kv-high-water" ? options.window.high_water_tokens : options.window.low_water_tokens) = tokens;
        }
        else if (flag == "--gpu-layers") options.gpu_layers = nonnegative(value, flag);
        else if (flag == "--vocoder-device") options.vocoder_device = value;
        else if (flag == "--interrupt" && value == "t2w") options.interrupt = Interrupt::T2W;
        else if (flag == "--interrupt" && value == "render") options.interrupt = Interrupt::Render;
        else throw std::invalid_argument("unknown option or invalid value: " + std::string(flag) + " " + std::string(value));
    }
    if (options.model.empty() || options.reference.empty() ||
        options.inputs.empty() == (options.mic_units == 0)) {
        throw std::invalid_argument("--model, --reference, and exactly one of --input or --mic are required");
    }
    if (first == 3 && options.debug_record_dir.empty())
        throw std::invalid_argument("P0 --session requires --debug-record-dir for WAV delivery");
    if ((options.window.high_water_tokens == 0) != (options.window.low_water_tokens == 0))
        throw std::invalid_argument("provide both --kv-high-water and --kv-low-water");
#if !defined(__APPLE__)
    if (options.play) throw std::invalid_argument("--mic and --play require a macOS CoreAudio build");
#endif
    return options;
}

std::string input_file(const fs::path& path) {
    if (!fs::is_regular_file(path)) throw std::runtime_error("required file not found: " + path.string());
    return fs::absolute(path).string();
}

BundleConfig bundle_config(const Options& options) {
    const auto root = fs::absolute(options.model).parent_path();
    const bool visual = std::any_of(options.inputs.begin(), options.inputs.end(), [](const FileUnit& u) { return !u.image.empty(); });
    if (visual && options.overlap_encode) throw std::invalid_argument("--overlap-encode is currently audio-only");
    (void)input_file(root / "tts/MiniCPM-o-4_5-projector-F16.gguf");
    for (const auto* file : {"encoder.gguf", "flow_matching.gguf", "flow_extra.gguf", "prompt_cache.gguf", "hifigan2.gguf"}) {
        (void)input_file(root / "token2wav-gguf" / file);
    }
    return {.model = input_file(options.model), .audio_model = input_file(root / "audio/MiniCPM-o-4_5-audio-F16.gguf"),
            .tts_model = input_file(root / "tts/MiniCPM-o-4_5-tts-F16.gguf"), .voice = input_file(options.reference),
            .gpu_layers = options.gpu_layers, .vocoder_device = options.vocoder_device,
            .vision_model = visual ? input_file(root / "vision/MiniCPM-o-4_5-vision-F16.gguf") : ""};
}

std::ofstream output_file(const fs::path& path) {
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(path, std::ios::binary);
    return output;
}

// Append accepted PCM immediately. Update the RIFF lengths before notifying
// the host so the advertised byte range is readable even while recording.
class ReplyWave {
public:
    explicit ReplyWave(fs::path path) : path_(std::move(path)) {}
    void append(const std::vector<float>& samples) {
        if (samples.size() > (std::numeric_limits<std::uint32_t>::max() - 36) / 2 - frames_)
            throw std::runtime_error("PCM is too large for RIFF/WAV");
        if (!out_.is_open()) {
            out_ = output_file(path_);
            out_.write("RIFF", 4); le(36, 4); out_.write("WAVEfmt ", 8);
            le(16, 4); le(1, 2); le(1, 2); le(sample_rate, 4); le(2 * sample_rate, 4); le(2, 2); le(16, 2);
            out_.write("data", 4); le(0, 4);
        }
        for (auto sample : samples)
            le(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp(sample, -1.0f, 1.0f) * 32767)), 2);
        frames_ += samples.size();
        const auto bytes = static_cast<std::uint32_t>(frames_ * 2);
        out_.seekp(4); le(36 + bytes, 4); out_.seekp(40); le(bytes, 4);
        out_.seekp(0, std::ios::end); out_.flush();
    }
private:
    void le(std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) out_.put(static_cast<char>((value >> (8 * i)) & 0xff));
    }
    fs::path path_;
    std::ofstream out_;
    std::size_t frames_ = 0;
};

class LlamaBackend final : public BackendPort {
    using Payload = std::variant<std::monostate, Encoded, Decoded, Tokens, Pcm>;
    struct Lane {
        std::optional<JobToken> token;
        std::future<Payload> work;
    };

public:
    LlamaBackend(RuntimeId id, const std::vector<FileUnit>& inputs, Id count, ModelBundle& bundle,
                 const SessionConfig& config, bool overlap_encode)
        : id_(id), inputs_(inputs), count_(count), session_(bundle, config), streaming_(config.streaming),
          overlap_encode_(overlap_encode) {}

    void capture(std::vector<std::int16_t> unit) { capture_ = std::move(unit); }

    bool open_turn() const { return session_.open_turn(epoch_); }
    std::optional<KvTelemetry> maintain_kv() { return session_.maintain_kv(); }
    bool forcing_listen() const { return force_listen_; }
    void set_force_listen(bool enabled) { force_listen_ = enabled; }
    void set_listen_prob_scale(float scale) { listen_prob_scale_ = scale; }
    void prepare_tail(Id id) {
        payload_ = Decoded{.speaks = true, .listen = true, .finish_turn = true};
        payload_id_ = id;
    }

    SubmitStatus try_submit(const JobToken& token) override {
        if (token.runtime_id != id_) return SubmitStatus::WrongRuntime;
        const auto& job = token.job;
        const auto stage = static_cast<std::size_t>(job.stage);
        if (stage >= last_id_.size() || job.id == 0 || job.id > count_ ||
            job.epoch != epoch_ || job.gate != Life::Active) return SubmitStatus::Invalid;
        if (job.stage == Stage::Encode ? (job.slot != 0 || job.lease != 0) : (job.slot != 1 || job.lease == 0)) {
            return SubmitStatus::Invalid;
        }
        if (job.id <= last_id_[stage]) return SubmitStatus::Duplicate;
        auto& line = lane(job.stage);
        if (line.token) return SubmitStatus::CapacityExceeded;
        if (job.stage == Stage::Encode) {
            if (encoded_ || (speech_.token && (!overlap_encode_ || speech_.token->job.stage != Stage::T2W))) {
                return SubmitStatus::CapacityExceeded;
            }
            line.work = std::async(std::launch::async, [this, job]() -> Payload {
                // APM is input state: it neither reads nor switches the acoustic epoch.
                return inputs_.empty() ? session_.encode(capture_) : session_.encode(inputs_[job.id - 1]);
            });
        } else {
            if (encode_.token) return SubmitStatus::CapacityExceeded;
            if (job.stage == Stage::LLM ? (!encoded_ || job.id != last_id_[0])
                                         : (stage != payload_.index() || job.id != payload_id_)) {
                return SubmitStatus::Invalid;
            }
            vocoder_started_.store(false, std::memory_order_relaxed);
            line.work = std::async(std::launch::async, [this, job, force_listen = force_listen_, scale = listen_prob_scale_]() -> Payload {
                session_.enter_epoch(job.epoch);
                switch (job.stage) {
                    case Stage::LLM: {
                        auto flags = inputs_.empty() ? UnitFlags{} : inputs_[job.id - 1].flags;
                        flags.force_listen = flags.force_listen || force_listen;
                        session_.set_listen_prob_scale(scale);
                        return session_.decode(*encoded_, job.id == count_, flags);
                    }
                    case Stage::TTS: return session_.synthesize(std::get<Decoded>(payload_));
                    case Stage::T2W: return session_.waveform(std::get<Tokens>(payload_),
                                                            overlap_encode_ ? &vocoder_started_ : nullptr);
                    case Stage::Encode: break;
                }
                throw std::logic_error("unrecognized speech stage");
            });
        }
        last_id_[stage] = job.id;
        line.token = token;
        return SubmitStatus::Accepted;
    }

    void notify_cancel(Epoch epoch) noexcept override { epoch_ = std::max(epoch_, epoch); }

    std::optional<BackendCompletion> poll_completion() override {
        // Process speech first so a prefetched embedding never delays PCM.
        for (auto* line : {&speech_, &encode_}) {
            if (!line->work.valid() || line->work.wait_for(0s) != std::future_status::ready) continue;
            auto result = line->work.get(); // join; a failed worker cannot assert safe completion
            BackendCompletion completion{*line->token};
            if (line == &encode_) {
                encoded_ = std::get<Encoded>(std::move(result));
                return completion;
            }
            if (completion.token.job.stage == Stage::LLM) encoded_.reset();
            payload_ = std::move(result);
            payload_id_ = completion.token.job.id;
            if (const auto* decoded = std::get_if<Decoded>(&payload_); decoded && decoded->speaks) {
                completion.decision = decoded->listen && streaming_ ? Decision::ListenWithTail : Decision::Speak;
            }
            if (const auto* pcm = std::get_if<Pcm>(&payload_)) completion.has_pcm = !pcm->samples.empty();
            return completion;
        }
        return {};
    }

    bool wait_activity(Stage stage) { return lane(stage).work.wait_for(5ms) == std::future_status::ready; }
    bool encode_pending() const { return encode_.token.has_value(); }
    bool vocoder_started() const { return vocoder_started_.load(std::memory_order_relaxed); }

    void retire(const JobToken& token) {
        auto& line = lane(token.job.stage);
        if (line.token != token) throw std::logic_error("Runtime retired an unmatched backend job");
        line.token.reset();
    }

    const Payload& payload() const { return payload_; }
    void clear() { payload_.emplace<std::monostate>(); }

private:
    Lane& lane(Stage stage) { return stage == Stage::Encode ? encode_ : speech_; }
    RuntimeId id_;
    const std::vector<FileUnit>& inputs_;
    Id count_;
    std::vector<std::int16_t> capture_;
    DuplexSession session_;
    bool streaming_;
    bool overlap_encode_;
    bool force_listen_ = false;
    float listen_prob_scale_ = 1.0f;
    std::atomic_bool vocoder_started_{};
    std::optional<Encoded> encoded_;
    Payload payload_;
    Id payload_id_ = 0;
    Epoch epoch_ = 1;
    std::array<Id, 4> last_id_{};
    // Join both before destroying storage or the engine if unwinding.
    Lane speech_, encode_;
};

void run(const Options& options, const BundleConfig& bundle_args, SessionWire* wire) {
    const Id unit_limit = options.mic_units ? static_cast<Id>(options.mic_units) : options.inputs.size();
    Config config;
    config.rolling = options.rolling_ledger || options.debug_record_dir.empty();
    if (!config.rolling) config.num_inputs = unit_limit;
    if (options.play || wire) config.interrupt_budget = 60;
    if (wire && !options.mic_units) config.suspend_budget = 60;
    config.input_capacity = 1;
    config.max_jobs = options.overlap_encode ? 2 : 1;
    config.allow_faults = true;
    Runtime runtime(config);
    std::optional<std::ofstream> trace;
    std::optional<ReplyWave> reply;
    if (!options.debug_record_dir.empty()) reply.emplace(options.debug_record_dir / "reply.wav");
    if (!config.rolling) {
        trace.emplace(output_file(options.debug_record_dir / "runtime.ndjson"));
        auto cfg = output_file(options.debug_record_dir / "runtime.cfg");
        write_model_config(cfg, config);
        cfg.close();
        write_snapshot(*trace, runtime.snapshot());
    }
    ModelBundle bundle(bundle_args);
    SessionConfig session_args{.startup_listen = options.startup_listen, .streaming = options.streaming};
    if (config.rolling || options.window.high_water_tokens > 0) session_args.sliding_window = options.window;
    LlamaBackend backend(runtime.runtime_id(), options.inputs, unit_limit, bundle,
                         session_args, options.overlap_encode);
    std::unique_ptr<AudioDevice> device;
    if (options.play) {
#if defined(__APPLE__)
        if (!wire) {
            std::signal(SIGUSR1, request_interrupt);
            std::signal(SIGINT, request_stop);
            std::cout << "audio_pid=" << getpid() << " (SIGUSR1 interrupts; use headphones)\n" << std::flush;
        }
#endif
        device = std::make_unique<AudioDevice>(options.mic_units > 0, /*playback=*/true);
        std::cout << "audio_ready=CoreAudio capture=" << (options.mic_units > 0) << " playback=1\n" << std::flush;
    }
    std::size_t accepted = 0, accepted_frames = 0, dropped = 0, stale_t2w = 0;
    bool next_input = false;
    Id requested_input = 0;
    bool sealed = false;

    const auto apply = [&](const Event& event) {
        auto result = runtime.apply(event);
        if (!result.applied()) throw std::runtime_error("Runtime rejected event: " + result.message);
        // Cut queued playback immediately after the transition commits. A slow
        // diagnostic sink must not delay invalidation of the software ring.
        if (device && (std::holds_alternative<events::UserInterrupt>(event) ||
                       std::holds_alternative<events::BeginSuspend>(event) ||
                       std::holds_alternative<events::ReportFault>(event))) device->invalidate_playback();
        if (trace) {
            write_snapshot(*trace, runtime.snapshot());
            if (wire) trace->flush(); // a forcibly stopped worker retains its last actual transition
        }
        for (const auto& effect : result.effects) {
            std::visit([&](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, effects::SubmitJob>) {
                    if (backend.try_submit(item.token) != SubmitStatus::Accepted) {
                        throw std::runtime_error("backend rejected a committed SubmitJob");
                    }
                    if (wire) wire->emit("stage", {{"stage", to_string(item.token.job.stage)}, {"id", item.token.job.id}, {"epoch", item.token.job.epoch}});
                } else if constexpr (std::is_same_v<T, effects::CancelEpoch>) {
                    backend.notify_cancel(item.new_epoch);
                } else if constexpr (std::is_same_v<T, effects::JobRetired>) {
                    backend.retire(item.token);
                } else if constexpr (std::is_same_v<T, effects::AudioAccepted>) {
                    const auto& pcm = std::get<Pcm>(backend.payload()).samples;
                    if (device) device->play(pcm);
                    const auto offset = accepted_frames;
                    if (reply) reply->append(pcm);
                    accepted_frames += pcm.size();
                    if (wire) wire->emit("audio", {{"id", item.audio.id}, {"epoch", item.audio.accepted_epoch},
                        {"offset_frames", offset}, {"frames", pcm.size()}, {"final", std::get<Pcm>(backend.payload()).final}});
                    ++accepted;
                } else if constexpr (std::is_same_v<T, effects::AudioDropped>) {
                    ++dropped;
                }
            }, effect);
        }
    };

    const auto interrupt = [&] {
        const auto state = runtime.snapshot().state;
        if (state.life == Life::Active && (config.rolling || state.interrupts < config.interrupt_budget)) {
            apply(events::UserInterrupt{});
            if (wire) wire->emit("interrupted", {{"epoch", state.epoch + 1}});
            return true;
        }
        if (wire) wire->emit("rejected", {{"reason", "interrupt unavailable"}});
        return false;
    };
    const auto service_controls = [&] {
        if (device) device->check();
        if (interrupt_requested.exchange(false, std::memory_order_relaxed)) interrupt();
        if (wire) wire->poll([&](const std::string& op, const nlohmann::json& record) {
            const auto state = runtime.snapshot().state;
            if (op == "finish") {
                if (!stop_requested.exchange(true)) {
                    wire->emit("finishing");
                }
            } else if (op == "interrupt" && !stop_requested) {
                interrupt();
            } else if ((op == "force_listen_on" || op == "force_listen_off") && !stop_requested && state.life == Life::Active) {
                const bool enabled = op == "force_listen_on";
                const bool cancel = enabled && !backend.forcing_listen();
                if (cancel && !interrupt()) return;
                backend.set_force_listen(enabled);
                wire->emit("force_listen", {{"enabled", enabled}, {"epoch", state.epoch + (cancel ? 1 : 0)}});
            } else if (op == "update_runtime_params" && !stop_requested && state.life == Life::Active) {
                const auto value = record.find("listen_prob_scale");
                const double scale = value != record.end() && value->is_number() ? value->get<double>() : -1;
                if (!(scale >= 0 && scale <= max_listen_prob_scale)) {
                    wire->emit("rejected", {{"reason", "listen_prob_scale must be a number in [0, 8]"}});
                    return;
                }
                const auto effective = static_cast<float>(scale);
                backend.set_listen_prob_scale(effective);
                wire->emit("runtime_params", {{"listen_prob_scale", effective}, {"epoch", state.epoch}});
            } else if (op == "suspend" && !options.mic_units && !stop_requested && state.life == Life::Active &&
                     (config.rolling || state.suspends < config.suspend_budget)) {
                apply(events::BeginSuspend{});
                next_input = false;
                requested_input = 0; // new credit will be published after Resume
                wire->emit("suspending", {{"epoch", state.epoch + 1}});
            } else if (op == "resume" && !stop_requested && state.life == Life::Suspended) {
                apply(events::Resume{});
                // Service any maintenance deferred during Draining before
                // dispatching another LLM writer.
                backend.maintain_kv();
                wire->emit("resumed", {{"epoch", state.epoch}});
            } else if (op == "next" && !options.mic_units && !next_input && !stop_requested &&
                       state.life == Life::Active && requested_input != 0) {
                next_input = true;
            } else {
                wire->emit("rejected", {{"reason", "command unavailable"}});
            }
        });
        if (stop_requested && device && options.mic_units) device->stop_capture();
    };

    bool interrupted = false;
    std::size_t captured_units = 0;
    int mic_peak = 0;
    std::vector<std::int16_t> mic_unit(options.mic_units ? capture_rate : 0);

    const auto request_input = [&](Id id, bool prefetch) {
        if (!wire || options.mic_units || stop_requested) return;
        if (requested_input != id) {
            requested_input = id;
            wire->emit("awaiting_input", {{"id", id}, {"prefetch", prefetch}});
        } else if (!prefetch && !next_input) {
            // The earlier grant remains valid; only now is the worker idle.
            wire->emit("input_idle", {{"id", id}});
        }
    };
    const auto admit = [&](Id id) {
        if (stop_requested || runtime.snapshot().state.life != Life::Active) return false;
        if (options.mic_units) {
            if (!device->read_unit(mic_unit)) return false;
            for (auto sample : mic_unit) mic_peak = std::max(mic_peak, std::abs(static_cast<int>(sample)));
            backend.capture(std::move(mic_unit));
            mic_unit.resize(capture_rate);
            ++captured_units;
            if (id == unit_limit) device->stop_capture();
        } else if (wire && !std::exchange(next_input, false)) {
            return false;
        }
        requested_input = 0;
        apply(events::AdmitInput{});
        apply(events::StartEncode{});
        return true;
    };
    const auto finish_job = [&](Stage stage, Id lookahead_id = 0) {
        while (!backend.wait_activity(stage)) {
            service_controls();
            if (lookahead_id && backend.vocoder_started() && admit(lookahead_id)) lookahead_id = 0;
        }
        service_controls();
        const auto done = backend.poll_completion().value();
        apply(completion_event(done));
        return done;
    };
    const auto pause_at_boundary = [&] {
        const auto state = runtime.snapshot().state;
        if (state.life == Life::Draining) {
            // Speech and render are already settled at this boundary. Retire
            // a prefetched Encode too, but keep its embedding for Resume.
            if (backend.encode_pending()) finish_job(Stage::Encode);
            apply(events::CompleteSuspend{});
            wire->emit("suspended", {{"epoch", state.epoch}});
        }
        while (runtime.snapshot().state.life == Life::Suspended) {
            if (stop_requested) return false;
            service_controls();
            if (!stop_requested && runtime.snapshot().state.life == Life::Suspended) std::this_thread::sleep_for(5ms);
        }
        return true;
    };

    try {
        apply(events::InitSystem{});
        if (wire) wire->emit("ready");
        for (Id id = 1; id <= unit_limit; ++id) {
            service_controls();
            if (!pause_at_boundary()) break;
            bool admitted = runtime.snapshot().state.admitted == id;
            if (!admitted && !stop_requested) {
                request_input(id, false);
                const auto deadline = std::chrono::steady_clock::now() + 5s;
                while (!stop_requested && !(admitted = admit(id))) {
                    service_controls();
                    if (!pause_at_boundary()) break;
                    if (requested_input == 0) request_input(id, false);
                    if (options.mic_units && std::chrono::steady_clock::now() >= deadline) {
                        throw std::runtime_error("no full microphone unit in 5 seconds; verify input device and permission");
                    }
                    if (!next_input && !stop_requested) std::this_thread::sleep_for(5ms);
                }
            }
            if (!admitted) {
                if (!backend.open_turn()) break;
                apply(events::SealSpeech{});
                backend.prepare_tail(id);
                sealed = true;
                if (wire) wire->emit("tail", {{"id", id}, {"epoch", runtime.snapshot().state.epoch}});
            } else {
                if (backend.encode_pending()) finish_job(Stage::Encode);
                if (!pause_at_boundary()) break;
                apply(events::StartLlm{});
                const auto llm = finish_job(Stage::LLM);
                const auto& decoded = std::get<Decoded>(backend.payload());
                const auto state = runtime.snapshot().state;
                // CompleteLlm has retired the GPU writer. Do not shift KV in
                // Draining/Suspended or from the worker while it still owns KV.
                const auto kv = state.life == Life::Active ? backend.maintain_kv() : std::nullopt;
                if (llm.token.job.epoch == state.epoch) {
                    std::cout << "input=" << id << " decision=" << to_string(llm.decision)
                              << " condition_chunks=" << decoded.conditions.size();
                    if (reply) std::cout << " text=" << decoded.text;
                    std::cout << '\n';
                    if (kv) {
                        std::cout << "kv input=" << id << " used=" << kv->used << " capacity=" << kv->capacity
                                  << " system_preserved=" << kv->system_preserved << " dropped_turns=" << kv->dropped_turns
                                  << " dropped_units=" << kv->dropped_units << '\n';
                    }
                    if (wire) {
                        nlohmann::json body = {{"id", id}, {"epoch", llm.token.job.epoch},
                            {"decision", to_string(llm.decision)}, {"text", decoded.text}};
                        if (kv) body["kv"] = {{"kv_used", kv->used}, {"kv_capacity", kv->capacity},
                            {"kv_system_preserved", kv->system_preserved}, {"dropped_turns", kv->dropped_turns},
                            {"dropped_units", kv->dropped_units}};
                        wire->emit("decision", std::move(body));
                    }
                }
            }
            const auto chunk = [&] { return runtime.snapshot().state.chunk_for(id).value(); };
            if (chunk() == ChunkState::Hidden) {
                apply(events::StartTts{});
                finish_job(Stage::TTS);
            }
            bool ready = false;
            if (chunk() == ChunkState::Tokens) {
                apply(events::StartT2w{});
                if (!interrupted && options.interrupt == Interrupt::T2W) {
                    apply(events::UserInterrupt{});
                    interrupted = true;
                }
                const auto lookahead_id = options.overlap_encode && !sealed && id < unit_limit ? id + 1 : 0;
                if (lookahead_id) request_input(lookahead_id, true);
                finish_job(Stage::T2W, lookahead_id);
                const auto& pcm = std::get<Pcm>(backend.payload());
                if (options.streaming) {
                    std::cout << "input=" << id << " windows=" << pcm.windows
                              << " final=" << pcm.final << " frames=" << pcm.samples.size() << '\n';
                }
                if (chunk() == ChunkState::Cancelled) ++stale_t2w;
                ready = chunk() == ChunkState::Ready;
                if (ready) apply(events::PublishAudio{id});
            }
            apply(events::ReclaimSlot{1}); // single-slot native worker
            if (ready) {
                apply(events::BeginRender{});
                if (wire) wire->emit("render_pending", {{"id", id}});
                if (!interrupted && options.interrupt == Interrupt::Render) {
                    apply(events::UserInterrupt{});
                    interrupted = true;
                }
                const auto n = std::get<Pcm>(backend.payload()).samples.size();
                const auto deadline = std::chrono::steady_clock::now() + 10s;
                while (device && chunk() == ChunkState::RenderPending && !device->can_play(n)) {
                    service_controls();
                    if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("playback backpressure exceeded 10 seconds");
                    std::this_thread::sleep_for(5ms);
                }
                service_controls();
                apply(events::CommitRender{});
            }
            backend.clear();
            if (!pause_at_boundary() || sealed) break;
        }
        if (device) {
            if (options.mic_units) device->stop_capture();
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (device->playback_pending()) {
                service_controls();
                if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("playback queue did not drain");
                std::this_thread::sleep_for(5ms);
            }
            device->finish_playback();
        }
        if (stop_requested && !sealed) apply(events::RequestClose{});
        else apply(events::FinishScenario{});
        apply(events::CompleteClose{});
    } catch (const std::exception& error) {
        if (!runtime.snapshot().state.jobs.empty()) {
            // The worker failed or its completion could not be processed. Do
            // not forge Complete* or destroy backing storage on this path.
            std::cerr << "unconfirmed device work: " << error.what() << '\n';
            try {
                apply(events::ReportFault{});
                apply(events::Quarantine{});
                if (trace) trace->flush();
                if (wire) wire->emit("error", {{"reason", error.what()}, {"life", "Quarantined"}});
            } catch (const std::exception& report_error) {
                std::cerr << "quarantine recording failed: " << report_error.what() << '\n';
            }
            std::_Exit(EXIT_FAILURE); // dedicated CLI process, no backend destruction
        }
        throw;
    }
    if (trace) trace->close();
    if (options.interrupt != Interrupt::None && !interrupted) {
        throw std::runtime_error("interrupt scenario never reached a speaking input; inspect decisions or provide more chunks");
    }
    if (wire) {
        const auto state = runtime.snapshot().state;
        wire->emit("closed", {{"frames", accepted_frames}, {"admitted", state.admitted}, {"committed", state.committed}});
    }
    std::cout << "terminal=Closed accepted_blocks=" << accepted << " dropped_blocks=" << dropped
              << " stale_t2w=" << stale_t2w << " samples=" << accepted_frames << '\n';
    if (device) {
        std::cout << "coreaudio_frames=" << device->device_frames() << " captured_frames=" << device->captured_frames()
                  << " admitted_mic_units=" << captured_units << " mic_peak=" << mic_peak << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << help;
        return 0;
    }
    std::unique_ptr<SessionWire> wire;
    try {
        if (argc >= 3 && std::string_view(argv[1]) == "--session") wire = std::make_unique<SessionWire>(argv[2]);
        auto options = parse(argc, argv, wire ? 3 : 1);
        const auto bundle = bundle_config(options);
        for (auto& input : options.inputs) {
            input.wav = input_file(input.wav);
            if (!input.image.empty()) input.image = input_file(input.image);
        }
        if (!options.debug_record_dir.empty() && !fs::create_directory(options.debug_record_dir)) {
            throw std::runtime_error("debug recording directory already exists: " + options.debug_record_dir.string());
        }
#ifdef OMNI_SESSION_FIXTURE
        configure_fixture(options.debug_record_dir);
#endif
        run(options, bundle, wire.get());
        return 0;
    } catch (const std::exception& error) {
        if (wire) wire->emit("error", {{"reason", error.what()}});
        std::cerr << "omni_audio_run: " << error.what() << " (see --help)\n";
        return 1;
    }
}
