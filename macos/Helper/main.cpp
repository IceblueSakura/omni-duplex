#include "omni/duplex.h"
#include "model-directory.hpp"

#include <nlohmann/json.hpp>

#include <sys/uio.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#endif

namespace {
using json = nlohmann::json;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint8_t control = 1, input_pcm = 2, output_pcm = 3;
constexpr std::uint8_t input_unit = 4;
constexpr std::size_t pcm_prefix = 28; // generation, seq, epoch, flags
constexpr std::size_t unit_prefix = 44;
constexpr std::size_t pcm_input_size = pcm_prefix + 2 * OD_PCM_INPUT_FRAMES;
constexpr std::size_t max_control = 65536, max_output = 1024 * 1024;
constexpr std::size_t max_legacy_input = 1 + pcm_input_size + OD_MAX_IMAGE_BYTES;
constexpr std::size_t max_input = 1 + unit_prefix + 2 * OD_PCM_INPUT_FRAMES + OD_MAX_IMAGE_BYTES + OD_MAX_TEXT_BYTES;

std::optional<uint64_t> current_footprint_bytes() {
#ifdef __APPLE__
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS &&
        count >= TASK_VM_INFO_REV1_COUNT) {
        return info.phys_footprint;
    }
#endif
    return std::nullopt;
}

void add_footprint(json& fields) {
    if (const auto bytes = current_footprint_bytes()) fields["footprint_bytes"] = *bytes;
}

static_assert(std::endian::native == std::endian::little, "Little-endian host required for wire PCM");

template<class T> T le(std::span<const uint8_t> bytes, std::size_t offset = 0) {
    T value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

template<class T> void write_le(uint8_t* dst, T value) {
    std::memcpy(dst, &value, sizeof(T));
}

class Frames {
public:
    Frames() {
        // Model diagnostics use stdout too. Reserve the original descriptor
        // for framed events and route those diagnostics to stderr instead.
        output_ = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        const int flags = fcntl(STDIN_FILENO, F_GETFL);
        if (output_ < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0 || flags < 0 ||
            fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) {
            throw std::runtime_error("cannot configure Helper stdio pipes");
        }
    }
    ~Frames() { close(output_); }
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;

    std::optional<Bytes> next() {
        for (;;) {
            const std::size_t avail = pending_.size() - read_offset_;
            if (avail >= sizeof(uint32_t)) {
                const auto span = std::span<const uint8_t>(pending_).subspan(read_offset_);
                const auto size = le<uint32_t>(span);
                if (size == 0 || size > max_input) throw std::runtime_error("invalid Helper frame length");
                if (size > max_legacy_input && avail > sizeof(uint32_t) &&
                    span[sizeof(uint32_t)] != input_unit) throw std::runtime_error("invalid Helper frame length");
                if (avail >= sizeof(uint32_t) + size) {
                    const auto first = pending_.begin() + static_cast<std::ptrdiff_t>(read_offset_ + sizeof(uint32_t));
                    const auto last = first + static_cast<std::ptrdiff_t>(size);
                    Bytes frame(first, last);
                    read_offset_ += sizeof(uint32_t) + size;
                    if (read_offset_ == pending_.size()) {
                        pending_.clear();
                        read_offset_ = 0;
                    } else if (read_offset_ >= 65536) {
                        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
                        read_offset_ = 0;
                    }
                    return frame;
                }
            }
            if (read_offset_ > 0 && read_offset_ >= pending_.size() / 2) {
                pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
                read_offset_ = 0;
            }
            std::array<uint8_t, 65536> bytes;
            const auto n = read(STDIN_FILENO, bytes.data(), bytes.size());
            if (n > 0) pending_.insert(pending_.end(), bytes.begin(), bytes.begin() + n);
            else if (n == 0) std::_Exit(EXIT_FAILURE); // abandoned, not a successful close
            else if (errno == EAGAIN || errno == EWOULDBLOCK) return std::nullopt;
            else if (errno != EINTR) throw std::runtime_error("Helper input read failed");
        }
    }

    void event(std::string_view name, json fields = json::object()) const {
        fields["event"] = name;
        fields["v"] = 1;
        const auto value = fields.dump(-1, ' ', false, json::error_handler_t::replace);
        send(control, {reinterpret_cast<const uint8_t*>(value.data()), value.size()});
    }

    void pcm(uint64_t generation, const od_event& event) const {
        if (event.frames > (max_output - 1 - pcm_prefix) / sizeof(int16_t)) {
            throw std::runtime_error("Helper output PCM exceeds the frame limit");
        }
        const std::size_t pcm_bytes = event.frames * sizeof(int16_t);
        const std::size_t body_len = pcm_prefix + pcm_bytes;
        if (body_len > max_output - 1) throw std::runtime_error("Helper output too large");
        std::array<uint8_t, 5 + pcm_prefix> header{};
        write_le(header.data(), static_cast<uint32_t>(body_len + 1));
        header[4] = output_pcm;
        write_le(header.data() + 5, generation);
        write_le(header.data() + 13, event.unit_seq);
        write_le(header.data() + 21, event.epoch);
        write_le(header.data() + 29, static_cast<uint32_t>(event.final != 0));
        if (pcm_bytes == 0) {
            write_all(header);
            return;
        }
        std::array<iovec, 2> iov{{
            {header.data(), header.size()},
            {const_cast<int16_t*>(event.pcm), pcm_bytes},
        }};
        write_iov(iov);
    }

private:
    void send(uint8_t kind, std::span<const uint8_t> data) const {
        if (data.size() > (kind == control ? max_control : max_output - 1)) throw std::runtime_error("Helper output too large");
        std::array<uint8_t, 5> header{};
        write_le(header.data(), static_cast<uint32_t>(data.size() + 1));
        header[4] = kind;
        if (data.empty()) {
            write_all(header);
            return;
        }
        std::array<iovec, 2> iov{{
            {header.data(), header.size()},
            {const_cast<uint8_t*>(data.data()), data.size()},
        }};
        write_iov(iov);
    }
    void write_all(std::span<const uint8_t> data) const {
        while (!data.empty()) {
            const auto n = write(output_, data.data(), data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) std::_Exit(EXIT_FAILURE); // host lost; never unwind unknown work
            data = data.subspan(static_cast<std::size_t>(n));
        }
    }
    void write_iov(std::span<iovec> parts) const {
        while (!parts.empty()) {
            const ssize_t n = writev(output_, parts.data(), static_cast<int>(parts.size()));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) std::_Exit(EXIT_FAILURE);
            auto written = static_cast<std::size_t>(n);
            while (!parts.empty() && written >= parts.front().iov_len) {
                written -= parts.front().iov_len;
                parts = parts.subspan(1);
            }
            if (!parts.empty() && written > 0) {
                parts.front().iov_base = static_cast<uint8_t*>(parts.front().iov_base) + written;
                parts.front().iov_len -= written;
            }
        }
    }
    int output_ = -1;
    Bytes pending_;
    std::size_t read_offset_ = 0;
};

int32_t field_int(const json& request, const char* key, int32_t fallback) {
    const auto field = request.find(key);
    if (field == request.end()) return fallback;
    if (!field->is_number_integer()) throw std::invalid_argument(std::string(key) + ": expected an integer");
    const auto n = field->get<double>(); // all valid int32 values are exact
    if (n < std::numeric_limits<int32_t>::min() || n > std::numeric_limits<int32_t>::max()) {
        throw std::invalid_argument(std::string(key) + ": integer outside range");
    }
    return static_cast<int32_t>(n);
}

float field_float(const json& request, const char* key, float fallback) {
    const auto field = request.find(key);
    if (field == request.end()) return fallback;
    if (!field->is_number()) throw std::invalid_argument(std::string(key) + ": expected a number");
    const auto n = field->get<double>();
    if (!std::isfinite(n)) throw std::invalid_argument(std::string(key) + ": non-finite number");
    return static_cast<float>(n);
}

json metrics_json(const od_unit_metrics& m) {
    json out = json::object();
    if (m.present & OD_METRIC_APM) out["ms_apm"] = m.ms_apm;
    if (m.present & OD_METRIC_VPM) out["ms_vpm"] = m.ms_vpm;
    if (m.present & OD_METRIC_LLM_PREFILL) out["ms_llm_prefill"] = m.ms_llm_prefill;
    if (m.present & OD_METRIC_LLM_DECODE) out["ms_llm_decode"] = m.ms_llm_decode;
    if (m.present & OD_METRIC_TTS) out["ms_tts"] = m.ms_tts;
    if (m.present & OD_METRIC_T2W_MEL) out["ms_t2w_mel"] = m.ms_t2w_mel;
    if (m.present & OD_METRIC_T2W_VOCODER) out["ms_t2w_vocoder"] = m.ms_t2w_vocoder;
    if (m.present & OD_METRIC_UNIT_WALL) out["ms_unit_wall"] = m.ms_unit_wall;
    if (m.present & OD_METRIC_PENDING) out["pending_units"] = m.pending_units;
    if (m.present & OD_METRIC_RTF) out["rtf"] = m.rtf;
    if (m.present & OD_METRIC_VISION_FRAME) {
        constexpr std::array names{"none", "encoded", "skipped_throttled", "skipped_audio_only"};
        out["vision_frame"] = names.at(m.vision_frame);
    }
    if (m.present & OD_METRIC_VISION_SLICES) out["vision_slices"] = m.vision_slices;
    return out;
}

json summary_json(const od_session_summary& s) {
    json out = json::object();
    if (s.present & OD_SUMMARY_TOTAL_UNITS) out["total_units"] = s.total_units;
    if (s.present & OD_SUMMARY_SPEAK_UNITS) out["speak_units"] = s.speak_units;
    if (s.present & OD_SUMMARY_LISTEN_UNITS) out["listen_units"] = s.listen_units;
    if (s.present & OD_SUMMARY_LISTEN_WITH_TAIL_UNITS) out["listen_with_tail_units"] = s.listen_with_tail_units;
    if (s.present & OD_SUMMARY_DROPPED_TURNS) out["dropped_turns"] = s.dropped_turns;
    if (s.present & OD_SUMMARY_DROPPED_UNITS) out["dropped_units"] = s.dropped_units;
    if (s.present & OD_SUMMARY_KV_PEAK_USED) out["kv_peak_used"] = s.kv_peak_used;
    if (s.present & OD_SUMMARY_FIRST_PCM_MS) out["first_pcm_ms"] = s.first_pcm_ms;
    if (s.present & OD_SUMMARY_DECISION_P50_MS) out["decision_p50_ms"] = s.decision_p50_ms;
    if (s.present & OD_SUMMARY_DECISION_P95_MS) out["decision_p95_ms"] = s.decision_p95_ms;
    if (s.present & OD_SUMMARY_UNIT_TOTAL_P50_MS) out["unit_total_p50_ms"] = s.unit_total_p50_ms;
    if (s.present & OD_SUMMARY_UNIT_TOTAL_P95_MS) out["unit_total_p95_ms"] = s.unit_total_p95_ms;
    return out;
}

std::optional<std::string> optional_c_string(const json& request, const char* key) {
    const auto it = request.find(key);
    if (it == request.end()) return std::nullopt;
    auto value = it->get<std::string>();
    if (value.find('\0') != std::string::npos) throw std::invalid_argument("embedded NUL in a control string");
    return value;
}

std::string c_string(std::string value) {
    if (value.find('\0') != std::string::npos) throw std::invalid_argument("embedded NUL in a control string");
    return value;
}

constexpr std::array vision_tiers{"audio_only", "throttled", "full"};
constexpr std::array pressure_levels{"nominal", "fair", "serious", "critical"};

template<class Enum, size_t N>
Enum parse_level(const std::array<const char*, N>& levels, std::string_view name, const char* error) {
    for (std::size_t i = 0; i < levels.size(); ++i) {
        if (name == levels[i]) return static_cast<Enum>(i);
    }
    throw std::invalid_argument(error);
}

class Helper {
public:
    Helper() {
        if (pipe(wake_pipe_) != 0) throw std::runtime_error("cannot create wake pipe");
        for (int fd : wake_pipe_) {
            const int flags = fcntl(fd, F_GETFL);
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || flags < 0 ||
                fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
                close(wake_pipe_[0]);
                close(wake_pipe_[1]);
                throw std::runtime_error("cannot configure wake pipe");
            }
        }
    }
    ~Helper() {
        if (session_) (void)od_session_set_wake_fd(session_, -1);
        for (int fd : wake_pipe_) {
            if (fd >= 0) close(fd);
        }
    }
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;

    void run() {
        frames_.event("hello", {{"capture_rate", OD_PCM_INPUT_HZ}, {"playback_rate", OD_PCM_OUTPUT_HZ}});
        while (running_) {
            const auto frame = frames_.next();
            if (frame) receive(*frame);
            if (!running_) break;
            if (!deliver() && !frame) {
                std::array<pollfd, 2> fds{{
                    {STDIN_FILENO, POLLIN, 0},
                    {wake_pipe_[0], POLLIN, 0},
                }};
                const nfds_t nfds = session_ ? 2 : 1;
                if (poll(fds.data(), nfds, -1) < 0 && errno != EINTR) {
                    throw std::runtime_error("Helper input poll failed");
                }
                if (session_ && (fds[1].revents & POLLIN)) {
                    drain_wake_pipe();
                }
            }
        }
    }

private:
    void drain_wake_pipe() const noexcept {
        std::array<uint8_t, 64> buf;
        while (read(wake_pipe_[0], buf.data(), buf.size()) > 0) {}
    }
    void reject(std::string_view op, const char* message) const {
        frames_.event("rejected", {{"op", op}, {"reason", message}, {"generation", generation_}});
    }

    void checked(std::string_view op, od_status status) const {
        if (status == OD_OK) return;
        if (status == OD_QUARANTINED) {
            frames_.event("faulted", {{"life", "quarantined"}, {"generation", generation_}, {"reason", od_last_error()}});
            std::_Exit(EXIT_FAILURE);
        }
        reject(op, *od_last_error() ? od_last_error() : "command unavailable");
    }

    void add_vision(json& fields, const od_vision_event* snapshot = nullptr) const {
        od_vision_event current{};
        if (session_) {
            if (!snapshot) {
                (void)od_session_vision_detail(session_, &current.loaded, &current.requested_tier,
                    &current.requested_stride, &current.effective_tier, &current.effective_stride,
                    &current.pressure, &current.reason);
                snapshot = &current;
            }
            fields["requested_tier"] = vision_tiers.at(snapshot->requested_tier);
            fields["requested_stride"] = snapshot->requested_stride;
            fields["tier"] = fields["effective_tier"] = vision_tiers.at(snapshot->effective_tier);
            fields["stride"] = snapshot->effective_stride;
            fields["pressure"] = pressure_levels.at(snapshot->pressure);
            fields["reason"] = snapshot->reason;
        } else if (bundle_) {
            (void)od_bundle_vision_loaded(bundle_, &current.loaded);
        }
        fields["vision_loaded"] = (snapshot ? snapshot->loaded : current.loaded) != 0;
    }

    void vision_state(double transition_ms, bool pending = false, const od_vision_event* snapshot = nullptr) const {
        json fields = json::object();
        if (session_) {
            fields["generation"] = generation_;
            fields["session_id"] = session_id_;
        }
        add_vision(fields, snapshot);
        if (transition_ms > 0) fields["ms_transition"] = transition_ms;
        if (pending) fields["pending"] = true;
        add_footprint(fields);
        frames_.event("vision_state", std::move(fields));
    }

    void receive_unit(std::span<const uint8_t> body) {
        if (!session_ || body.size() < unit_prefix || le<uint64_t>(body) != generation_) {
            reject("push_unit", "invalid media unit header or stale session generation");
            return;
        }
        const auto max_slice_nums = le<uint32_t>(body, 28);
        const auto pcm_frames = le<uint32_t>(body, 32);
        const auto image_size = le<uint32_t>(body, 36);
        const auto text_size = le<uint32_t>(body, 40);
        const uint64_t expected = unit_prefix + uint64_t{pcm_frames} * 2 + image_size + text_size;
        if (max_slice_nums > OD_MAX_VISION_SLICES || (pcm_frames != 0 && pcm_frames != OD_PCM_INPUT_FRAMES) ||
            image_size > OD_MAX_IMAGE_BYTES || text_size > OD_MAX_TEXT_BYTES || body.size() != expected) {
            reject("push_unit", "invalid media unit counts or length");
            return;
        }

        od_media_unit unit = od_default_media_unit();
        unit.flags = le<uint32_t>(body, 24);
        unit.max_slice_nums = static_cast<int32_t>(max_slice_nums);
        std::array<int16_t, OD_PCM_INPUT_FRAMES> pcm;
        if (pcm_frames != 0) {
            std::memcpy(pcm.data(), body.data() + unit_prefix, pcm.size() * sizeof(int16_t));
            unit.pcm = pcm.data();
            unit.pcm_frames = pcm_frames;
        }
        const auto image_offset = unit_prefix + 2 * pcm_frames;
        if (image_size != 0) {
            const auto image = body.subspan(image_offset, image_size);
            unit.image_bytes = image.data();
            unit.image_size = image.size();
        }
        if (text_size != 0) {
            const auto text = body.subspan(image_offset + image_size, text_size);
            unit.user_text = reinterpret_cast<const char*>(text.data());
            unit.user_text_size = text.size();
        }
        const auto seq = le<uint64_t>(body, 8), epoch = le<uint64_t>(body, 16);
        checked("push_unit", od_session_push_unit(session_, seq, epoch, &unit));
    }

    void receive(std::span<const uint8_t> frame) {
        const auto body = frame.subspan(1);
        if (frame.front() == input_pcm) {
            if (!session_ || body.size() < pcm_input_size || le<uint64_t>(body) != generation_) {
                reject("push_unit", "invalid PCM or stale session generation");
                return;
            }
            std::array<int16_t, OD_PCM_INPUT_FRAMES> pcm;
            std::memcpy(pcm.data(), body.data() + pcm_prefix, pcm.size() * sizeof(int16_t));
            const auto image = body.subspan(pcm_input_size);
            checked("push_unit", od_session_push_media(session_, le<uint64_t>(body, 8), le<uint64_t>(body, 16), pcm.data(),
                                                        pcm.size(), image.data(), image.size(), le<uint32_t>(body, 24)));
            return;
        }
        if (frame.front() == input_unit) { receive_unit(body); return; }
        if (frame.front() != control) { reject("", "unknown input frame type"); return; }
        if (body.size() > max_control) { reject("", "control frame exceeds 65536 bytes"); return; }
        const auto request = json::parse(body.begin(), body.end(), nullptr, false);
        std::string op;
        try {
            if (!request.is_object() || field_int(request, "v", 0) != 1) throw std::invalid_argument("expected a v1 control object");
            op = request.at("op").get<std::string>();
            command(op, request);
        } catch (const json::exception&) {
            reject(op, "wrong type or missing control field");
        } catch (const std::invalid_argument& error) {
            reject(op, error.what());
        }
    }

    void handle_load_bundle(std::string_view op, const json& request) {
        if (bundle_) { reject(op, "bundle already loaded"); return; }
        const auto voice = c_string(request.at("reference_audio_path").get<std::string>());
        const bool scoped = request.contains("model_directory_bookmark");
        if (scoped != request.contains("model_filename") || scoped == request.contains("model_path")) {
            throw std::invalid_argument("supply either model_directory_bookmark and model_filename, or model_path");
        }
        std::unique_ptr<ModelDirectoryAccess> access;
        std::string model;
        if (scoped) {
            access = std::make_unique<ModelDirectoryAccess>(request.at("model_directory_bookmark").get<std::string>());
            model = access->model_path(c_string(request.at("model_filename").get<std::string>()));
        } else {
            model = c_string(request.at("model_path").get<std::string>());
        }
        auto options = od_default_bundle_options();
        options.model_path = model.c_str();
        options.reference_audio_path = voice.c_str();
        options.n_ctx = field_int(request, "n_ctx", options.n_ctx);
        options.n_gpu_layers = field_int(request, "n_gpu_layers", options.n_gpu_layers);
        options.n_threads = field_int(request, "n_threads", options.n_threads);
        options.enable_vision = request.value("enable_vision", false);
        const auto device = c_string(request.value("token2wav_device", std::string(options.token2wav_device)));
        options.token2wav_device = device.c_str();
        options.progress_user_data = &frames_;
        options.progress_cb = [](const char* stage, float progress, void* data) {
            json fields{{"stage", stage}};
            if (std::isfinite(progress) && progress >= 0 && progress <= 1) fields["progress"] = progress;
            static_cast<const Frames*>(data)->event("bundle_loading", std::move(fields));
        };
        const auto result = od_bundle_open(&options, &bundle_);
        if (result != OD_OK) { checked(op, result); return; }
        model_access_ = std::move(access);
        json fields = json::object();
        add_footprint(fields);
        frames_.event("bundle_ready", std::move(fields));
    }

    void handle_set_voice(std::string_view op, const json& request) {
        if (!bundle_ || session_) { reject(op, "requires a loaded, idle bundle"); return; }
        const auto reference = c_string(request.at("reference_audio_path").get<std::string>());
        const auto cache = optional_c_string(request, "prompt_cache_path");
        const auto directory = optional_c_string(request, "prompt_bundle_dir");
        auto voice = od_default_voice_profile();
        voice.reference_audio_path = reference.c_str();
        if (cache) voice.prompt_cache_path = cache->c_str();
        if (directory) voice.prompt_bundle_dir = directory->c_str();
        double ms = 0;
        const auto result = od_bundle_set_voice(bundle_, &voice, &ms);
        if (result != OD_OK) { checked(op, result); return; }
        const char* source = voice.prompt_bundle_dir ? "prompt_bundle" :
            voice.prompt_cache_path ? "prompt_cache" : "default";
        json fields{{"reference_audio_path", reference}, {"prompt_source", source}};
        if (ms > 0) fields["ms_transition"] = ms;
        add_footprint(fields);
        frames_.event("voice_state", std::move(fields));
    }

    void handle_create_session(std::string_view op, const json& request) {
        if (!bundle_ || session_) { reject(op, "requires a loaded, idle bundle"); return; }
        if (generation_ == std::numeric_limits<uint64_t>::max()) throw std::runtime_error("session generations exhausted");
        auto id = c_string(request.at("session_id").get<std::string>());
        const auto prompt = optional_c_string(request, "system_prompt");
        auto options = od_default_session_options();
        options.session_id = id.c_str();
        if (prompt) options.system_prompt = prompt->c_str();
        options.startup_listen = field_int(request, "startup_listen", options.startup_listen);
        options.kv_high_water = field_int(request, "kv_high_water", options.kv_high_water);
        options.kv_low_water = field_int(request, "kv_low_water", options.kv_low_water);
        options.overlap_encode = request.value("overlap_encode", options.overlap_encode != 0);
        options.listen_prob_scale = field_float(request, "listen_prob_scale", options.listen_prob_scale);
        options.max_new_speak_tokens_per_chunk = field_int(
            request, "max_new_speak_tokens_per_chunk", options.max_new_speak_tokens_per_chunk);
        options.llm_temperature = field_float(request, "llm_temperature", options.llm_temperature);
        options.tts_temperature = field_float(request, "tts_temperature", options.tts_temperature);
        options.vision_tier = parse_level<od_vision_tier>(vision_tiers, request.value("vision_tier", std::string("audio_only")),
                                                          "unknown vision tier");
        options.vision_stride = field_int(request, "vision_stride", options.vision_stride);
        const auto created = od_session_create(bundle_, &options, &session_);
        if (created != OD_OK) { checked(op, created); return; }
        session_id_ = std::move(id);
        ++generation_;
        drain_wake_pipe();
        (void)od_session_set_wake_fd(session_, wake_pipe_[1]);
        const auto started = od_session_command(session_, OD_START);
        if (started != OD_OK && started != OD_QUARANTINED) {
            (void)od_session_set_wake_fd(session_, -1);
            (void)od_session_destroy(session_);
            session_ = nullptr;
            --generation_;
        }
        checked(op, started);
    }

    void handle_session_control(std::string_view op, const json& request) {
        const auto generation = request.find("generation");
        if (!session_ || generation == request.end() || !generation->is_number_unsigned() ||
            generation->get<uint64_t>() != generation_) { reject(op, "stale session generation"); return; }
        for (const auto& [name, action] : commands_) {
            if (op == name) { checked(op, od_session_command(session_, action)); return; }
        }
        if (op == "set_vision_tier" || op == "set_vision_policy" || op == "set_pressure") {
            od_status result;
            if (op == "set_vision_tier") {
                const auto tier = parse_level<od_vision_tier>(vision_tiers, request.at("tier").get<std::string>(), "unknown vision tier");
                const auto stride = field_int(request, "stride", od_default_session_options().vision_stride);
                result = od_session_set_vision_tier(session_, tier, stride, nullptr);
            } else if (op == "set_pressure") {
                const auto pressure = parse_level<od_pressure_level>(pressure_levels, request.at("level").get<std::string>(),
                                                                    "unknown pressure level");
                result = od_session_set_pressure(session_, pressure, nullptr);
            } else {
                auto policy = od_default_vision_policy();
                policy.auto_throttle_while_speaking = request.value("auto_throttle_while_speaking", false);
                policy.throttled_stride = field_int(request, "throttled_stride", policy.throttled_stride);
                if (const auto units = request.find("idle_unload_units"); units != request.end()) {
                    if (!units->is_number_unsigned() || units->get<uint64_t>() > std::numeric_limits<uint32_t>::max()) {
                        throw std::invalid_argument("idle_unload_units must be a non-negative 32-bit integer");
                    }
                    policy.idle_unload_units = units->get<uint32_t>();
                }
                result = od_session_set_vision_policy(session_, &policy);
            }
            if (result == OD_AGAIN) vision_state(0, true);
            else checked(op, result); // OD_OK is acknowledged by OD_VISION_STATE.
            return;
        }
        if (op == "ack_playback") {
            const auto uint_field = [&](const char* key) {
                const auto& field = request.at(key);
                if (!field.is_number_unsigned()) throw std::invalid_argument(std::string(key) + ": expected a non-negative integer");
                return field.get<uint64_t>();
            };
            const auto seq = uint_field("unit_seq"), epoch = uint_field("epoch"), frames = uint_field("played_frames");
            const auto result = od_session_ack_playback(session_, seq, epoch, frames);
            if (result != OD_OK) { checked(op, result); return; }
            frames_.event("playback_acked", {{"generation", generation_}, {"unit_seq", seq}, {"epoch", epoch},
                                             {"played_frames", frames}});
            return;
        }
        if (op == "update_runtime_params") {
            if (!request.contains("listen_prob_scale")) {
                throw std::invalid_argument("listen_prob_scale is required");
            }
            const auto scale = field_float(request, "listen_prob_scale", 1.0f);
            const auto result = od_session_set_listen_prob_scale(session_, scale);
            if (result == OD_OK) frames_.event("runtime_params", {{"generation", generation_}, {"listen_prob_scale", scale}});
            else checked(op, result);
            return;
        }
        reject(op, "unknown or malformed control operation");
    }

    void command(std::string_view op, const json& request) {
        if (op == "get_status") {
            json fields{{"bundle_loaded", bundle_ != nullptr}, {"session_active", session_ != nullptr},
                        {"generation", generation_}};
            add_vision(fields);
            if (session_) {
                fields["vision_tier"] = fields.at("tier");
                fields["vision_stride"] = fields.at("stride");
            }
            add_footprint(fields);
            frames_.event("status", std::move(fields));
        } else if (op == "load_bundle") {
            handle_load_bundle(op, request);
        } else if (op == "set_vision") {
            if (!bundle_ || session_) { reject(op, "requires a loaded, idle bundle"); return; }
            double ms = 0;
            const auto result = od_bundle_set_vision(bundle_, request.at("enabled").get<bool>(), &ms);
            if (result == OD_OK) vision_state(ms);
            else checked(op, result);
        } else if (op == "set_voice") {
            handle_set_voice(op, request);
        } else if (op == "unload_bundle" || op == "shutdown") {
            if (session_) { reject(op, "close the active session first"); return; }
            if (bundle_) {
                (void)od_bundle_destroy(bundle_);
                bundle_ = nullptr;
                model_access_.reset();
            }
            if (op == "shutdown") {
                frames_.event("bye");
            } else {
                json fields = json::object();
                add_footprint(fields);
                frames_.event("bundle_unloaded", std::move(fields));
            }
            running_ = op != "shutdown";
        } else if (op == "create_session") {
            handle_create_session(op, request);
        } else {
            handle_session_control(op, request);
        }
    }

    bool deliver() {
        if (!session_) return false;
        od_event event;
        const auto result = od_session_poll(session_, &event);
        if (result == OD_AGAIN) return false;
        if (result != OD_OK) {
            checked("poll", result);
            throw std::runtime_error("Helper controller failed");
        }
        if (event.kind == OD_AUDIO_PCM) { frames_.pcm(generation_, event); return true; }
        if (event.kind == OD_VISION_STATE) {
            if (event.fault != OD_OK) reject(event.vision.operation ? event.vision.operation : "vision_policy", event.text);
            vision_state(event.vision.transition_ms, false, &event.vision);
            return true;
        }

        json fields{{"generation", generation_}, {"session_id", event.session_id}, {"epoch", event.epoch}};
        std::string_view name;
        if (event.has_kv) {
            fields["kv"] = {{"kv_used", event.kv.used}, {"kv_capacity", event.kv.capacity},
                {"kv_system_preserved", event.kv.system_preserved}, {"dropped_turns", event.kv.dropped_turns},
                {"dropped_units", event.kv.dropped_units}, {"kv_revision", event.kv.revision},
                {"rolled_back_units", event.kv.rolled_back_units}, {"rolled_back_tokens", event.kv.rolled_back_tokens}};
        }
        if (event.has_metrics) {
            fields["metrics"] = metrics_json(event.metrics);
        }
        switch (event.kind) {
            case OD_SESSION_READY: name = "session_ready"; break;
            case OD_INPUT_CREDIT:
                name = "input_credit"; fields["next_unit_seq"] = event.unit_seq; fields["prefetch"] = event.prefetch != 0; break;
            case OD_INPUT_IDLE:
                name = "input_idle"; fields["next_unit_seq"] = event.unit_seq; break;
            case OD_STAGE:
                name = "stage"; fields["unit_seq"] = event.unit_seq; fields["stage"] = stages_.at(event.stage); break;
            case OD_DECISION:
                name = "decision"; fields["unit_seq"] = event.unit_seq; fields["decision"] = decisions_.at(event.decision);
                fields["text"] = std::string_view(event.text, event.text_size); break;
            case OD_UNIT_METRICS:
                name = "unit_metrics"; fields["unit_seq"] = event.unit_seq; break;
            case OD_INTERRUPTED: name = "interrupted"; break;
            case OD_FORCE_LISTEN_CHANGED:
                name = "force_listen"; fields["enabled"] = event.force_listen != 0; break;
            case OD_SUSPENDED: name = "suspended"; break;
            case OD_RESUMED: name = "resumed"; break;
            case OD_CLOSED:
                name = "closed"; fields["admitted"] = event.admitted; fields["committed"] = event.committed;
                fields["aborted"] = event.aborted != 0;
                if (event.has_summary) fields["summary_metrics"] = summary_json(event.summary);
                break;
            case OD_FAULTED:
                name = "faulted"; fields["life"] = event.fault == OD_QUARANTINED ? "quarantined" : "failed";
                fields["reason"] = std::string_view(event.text, event.text_size); break;
            case OD_VISION_STATE:
            case OD_AUDIO_PCM: throw std::logic_error("unexpected control event");
        }
        if (event.kind == OD_CLOSED || (event.kind == OD_FAULTED && event.fault != OD_QUARANTINED)) {
            (void)od_session_set_wake_fd(session_, -1);
            drain_wake_pipe();
            (void)od_session_destroy(session_);
            session_ = nullptr;
        }
        if (event.kind == OD_SESSION_READY || event.kind == OD_UNIT_METRICS ||
            event.kind == OD_RESUMED || event.kind == OD_CLOSED) {
            add_footprint(fields);
        }
        frames_.event(name, std::move(fields));
        if (event.kind == OD_FAULTED && event.fault == OD_QUARANTINED) std::_Exit(EXIT_FAILURE);
        return true;
    }

    static constexpr std::array commands_{
        std::pair{"interrupt", OD_INTERRUPT}, std::pair{"suspend", OD_SUSPEND}, std::pair{"resume", OD_RESUME},
        std::pair{"force_listen_on", OD_FORCE_LISTEN_ON}, std::pair{"force_listen_off", OD_FORCE_LISTEN_OFF},
        std::pair{"finish", OD_FINISH}, std::pair{"abort", OD_ABORT},
    };
    static constexpr std::array stages_{"encode", "llm", "tts", "t2w"};
    static constexpr std::array decisions_{"listen", "speak", "listen_with_tail"};
    Frames frames_;
    int wake_pipe_[2]{-1, -1};
    std::unique_ptr<ModelDirectoryAccess> model_access_;
    od_bundle* bundle_ = nullptr;
    od_session* session_ = nullptr;
    std::string session_id_;
    uint64_t generation_ = 0;
    bool running_ = true;
};
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "Usage: omni-duplex-helper --stdio\n"
                     "Serve the binary memory protocol on stdin/stdout; diagnostics go to stderr.\n"
                     "See docs/helper-protocol.md for frame layout and commands.\n";
        return EXIT_SUCCESS;
    }
    if (argc != 2 || std::string_view(argv[1]) != "--stdio") {
        std::cerr << "omni-duplex-helper: expected --stdio (see --help)\n";
        return EXIT_FAILURE;
    }
    std::signal(SIGPIPE, SIG_IGN);
    try { Helper().run(); }
    catch (const std::exception& error) {
        std::cerr << "omni-duplex-helper: " << error.what() << '\n';
        std::_Exit(EXIT_FAILURE);
    }
    return EXIT_SUCCESS;
}
