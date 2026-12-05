#pragma once

#include "engine.hpp"
#include "omni/backend.hpp"
#include "omni/duplex.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

namespace omni::staged {

class LlamaBackend final : public BackendPort {
    using Payload = std::variant<std::monostate, Encoded, Decoded, Tokens, Pcm>;

    class LaneWorker {
    public:
        LaneWorker() = default;
        LaneWorker(const LaneWorker&) = delete;
        LaneWorker& operator=(const LaneWorker&) = delete;
        ~LaneWorker() {
            {
                std::lock_guard<std::mutex> lock(mtx_);
                stop_ = true;
            }
            cv_.notify_one();
            if (thread_.joinable()) {
                thread_.join();
            }
        }

        void set_wake(void (*fn)(void*), void* ctx) noexcept {
            std::lock_guard<std::mutex> lock(mtx_);
            wake_fn_ = fn;
            wake_ctx_ = ctx;
        }

        template<class Fn>
        void submit(Fn&& fn) {
            std::lock_guard<std::mutex> lock(mtx_);
            ready_.store(false, std::memory_order_release);
            result_.emplace<std::monostate>();
            error_ = nullptr;
            has_task_ = true;
            busy_ = true;
            task_ = std::forward<Fn>(fn);
            if (!thread_.joinable()) {
                thread_ = std::thread([this] { run(); });
            }
            cv_.notify_one();
        }

        bool try_take(Payload& out) {
            if (!ready_.load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lock(mtx_);
            ready_.store(false, std::memory_order_release);
            auto err = std::exchange(error_, nullptr);
            if (err) std::rethrow_exception(err);
            out = std::move(result_);
            result_.emplace<std::monostate>();
            return true;
        }

        bool wait_ready(std::chrono::milliseconds timeout) {
            if (ready_.load(std::memory_order_acquire)) return true;
            std::unique_lock<std::mutex> lock(mtx_);
            return done_cv_.wait_for(lock, timeout, [&] { return ready_.load(std::memory_order_relaxed); });
        }

    private:
        void run() {
            for (;;) {
                std::function<Payload()> work;
                void (*wake_fn)(void*) = nullptr;
                void* wake_ctx = nullptr;
                {
                    std::unique_lock<std::mutex> lock(mtx_);
                    cv_.wait(lock, [&] { return stop_ || has_task_; });
                    if (stop_ && !has_task_) return;
                    work = std::move(task_);
                    has_task_ = false;
                    wake_fn = wake_fn_;
                    wake_ctx = wake_ctx_;
                }
#ifndef OMNI_SESSION_FIXTURE
                install_vocoder_wake(wake_fn, wake_ctx);
#endif
                Payload value;
                std::exception_ptr err;
                try { value = work(); }
                catch (...) { err = std::current_exception(); }
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    result_ = std::move(value);
                    error_ = err;
                    busy_ = false;
                    ready_.store(true, std::memory_order_release);
                    wake_fn = wake_fn_;
                    wake_ctx = wake_ctx_;
                }
                done_cv_.notify_all();
                if (wake_fn) wake_fn(wake_ctx);
            }
        }

        std::mutex mtx_;
        std::condition_variable cv_;
        std::condition_variable done_cv_;
        std::thread thread_;
        std::function<Payload()> task_;
        Payload result_;
        std::exception_ptr error_;
        std::atomic_bool ready_{false};
        bool has_task_ = false;
        bool busy_ = false;
        bool stop_ = false;
        void (*wake_fn_)(void*) = nullptr;
        void* wake_ctx_ = nullptr;
    };

    struct Lane {
        std::optional<JobToken> token;
        LaneWorker worker;
    };

public:
    LlamaBackend(RuntimeId id, const std::vector<FileUnit>& inputs, Id count, ModelBundle& bundle,
                 const SessionConfig& config, bool overlap_encode)
        : id_(id), inputs_(inputs), count_(count), session_(bundle, config), streaming_(config.streaming),
          overlap_encode_(overlap_encode), vision_stride_(session_.vision_loaded() ? 1 : 0) {}

    void set_wake(void (*fn)(void*), void* ctx) noexcept {
        encode_.worker.set_wake(fn, ctx);
        speech_.worker.set_wake(fn, ctx);
    }

    void capture(std::vector<std::int16_t> unit, UnitFlags flags = {}, std::vector<std::uint8_t> image = {},
                 int max_slice_nums = 1, std::string user_text = {}) {
        capture_ = std::move(unit);
        capture_flags_ = flags;
        capture_image_ = std::move(image);
        capture_max_slice_nums_ = max_slice_nums;
        capture_text_ = std::move(user_text);
    }

    bool set_vision_stride(int stride) {
        if (encode_pending()) throw std::logic_error("Vision transition requires idle encoder");
        const bool changed = session_.set_vision_loaded(stride != 0);
        if (vision_stride_ != stride) {
            vision_stride_ = stride;
            vision_phase_.reset();
        }
        return changed;
    }
    bool vision_loaded() const {
        return encode_pending() ? vision_stride_ != 0 : session_.vision_loaded();
    }
    bool open_turn() const { return session_.open_turn(epoch_); }
    std::optional<KvTelemetry> maintain_kv() { return session_.maintain_kv(); }
    std::optional<KvTelemetry> maintain_kv(std::optional<KvTelemetry>* before_slide) {
        return session_.maintain_kv(before_slide);
    }
    std::optional<KvTelemetry> prepare_input_kv(std::optional<KvTelemetry>* before_slide = nullptr) {
        return session_.prepare_input_kv(encoded_.value(), before_slide);
    }
    std::optional<KvTelemetry> kv_status() const { return session_.kv_status(); }
    bool forcing_listen() const { return force_listen_; }
    void set_force_listen(bool enabled) { force_listen_ = enabled; }
    void set_listen_prob_scale(float scale) { listen_prob_scale_ = scale; }
    void rollback_unheard(Epoch epoch) noexcept { session_.rollback_unheard(epoch); }
    void recover_kv() { session_.recover_kv(); }
    void pcm_delivered(Id id, Epoch epoch, std::size_t frames) {
        session_.pcm_delivered(id, epoch, frames, id == tail_id_);
    }
    bool ack_playback(Id id, Epoch epoch, std::uint64_t frames) { return session_.ack_playback(id, epoch, frames); }
    void prepare_tail(Id id) {
        payload_ = Decoded{.speaks = true, .listen = true, .finish_turn = true};
        payload_id_ = id;
        tail_id_ = id;
    }

    SubmitStatus try_submit(const JobToken& token) override {
        if (token.runtime_id != id_) return SubmitStatus::WrongRuntime;
        const auto& job = token.job;
        const auto stage = static_cast<std::size_t>(job.stage);
        if (stage >= last_id_.size() || job.id == 0 || job.id > count_ ||
            job.epoch != epoch_ || job.gate != Life::Active) return SubmitStatus::Invalid;
        if (job.id <= last_id_[stage]) return SubmitStatus::Duplicate;
        auto& line = lane(job.stage);
        if (line.token) return SubmitStatus::CapacityExceeded;
        if (job.stage == Stage::Encode) {
            if (encoded_ || (speech_.token && (!overlap_encode_ || speech_.token->job.stage != Stage::T2W))) {
                return SubmitStatus::CapacityExceeded;
            }
            std::vector<std::uint8_t> image;
            const bool supplied = !capture_image_.empty();
            const bool force_select = capture_.empty() && capture_text_.empty();
            if (select_image(supplied, force_select)) image.swap(capture_image_);
            else if (supplied) capture_image_.clear();
            vision_frame_ = !supplied ? OD_VISION_FRAME_NONE : !image.empty() ? OD_VISION_FRAME_ENCODED
                : vision_stride_ == 0 ? OD_VISION_FRAME_SKIPPED_AUDIO_ONLY : OD_VISION_FRAME_SKIPPED_THROTTLED;
            line.worker.submit([this, job, image = std::move(image)]() -> Payload {
                if (!inputs_.empty()) return session_.encode(inputs_[job.id - 1]);
#ifdef OMNI_SESSION_FIXTURE
                return session_.encode(capture_, image);
#else
                return session_.encode(capture_, image, capture_max_slice_nums_, std::move(capture_text_));
#endif
            });
        } else {
            if (encode_.token) return SubmitStatus::CapacityExceeded;
            if (job.stage == Stage::LLM ? (!encoded_ || job.id != last_id_[0])
                                         : (stage != payload_.index() || job.id != payload_id_)) {
                return SubmitStatus::Invalid;
            }
            vocoder_started_.store(false, std::memory_order_relaxed);
            if (job.stage == Stage::LLM) {
#ifndef OMNI_SESSION_FIXTURE
                if (!inputs_.empty()) prepare_input_kv();
#endif
                session_.begin_llm();
            }
            line.worker.submit([this, job, force_listen = force_listen_, scale = listen_prob_scale_]() -> Payload {
                session_.enter_epoch(job.epoch);
                switch (job.stage) {
                    case Stage::LLM: {
                        auto flags = inputs_.empty() ? capture_flags_ : inputs_[job.id - 1].flags;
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

    void notify_cancel(Epoch epoch) noexcept override {
        if (epoch <= epoch_) return;
        epoch_ = epoch;
        session_.invalidate_llm();
    }

    std::optional<BackendCompletion> poll_completion() override {
        for (auto* line : {&speech_, &encode_}) {
            if (!line->token) continue;
            Payload result;
            if (!line->worker.try_take(result)) continue;
            BackendCompletion completion{*line->token};
            if (line == &encode_) {
                encoded_ = std::get<Encoded>(std::move(result));
                return completion;
            }
            if (completion.token.job.stage == Stage::LLM) {
                const auto& job = completion.token.job;
                const bool live = session_.retire_llm(job.id, job.epoch, std::move(*encoded_), std::get<Decoded>(result));
                encoded_.reset();
                if (!live) result = Decoded{};
            }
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

    bool wait_activity(Stage stage) { return lane(stage).worker.wait_ready(std::chrono::milliseconds(5)); }
    bool encode_pending() const { return encode_.token.has_value(); }
    bool queued_image_only() const {
        return !capture_image_.empty() && capture_.empty() && capture_text_.empty();
    }
    bool vocoder_started() const { return vocoder_started_.load(std::memory_order_acquire); }

    void retire(const JobToken& token) {
        auto& line = lane(token.job.stage);
        if (line.token != token) throw std::logic_error("Runtime retired an unmatched backend job");
        line.token.reset();
        if (token.job.stage == Stage::LLM) session_.recover_kv();
    }

    const std::optional<Encoded>& encoded() const { return encoded_; }
    od_vision_frame_status vision_frame() const { return vision_frame_; }
    const Payload& payload() const { return payload_; }
    void clear() { payload_.emplace<std::monostate>(); }

private:
    bool select_image(bool supplied, bool force_select) {
        if (vision_stride_ <= 1) return vision_stride_ == 1 && supplied;
        // Anchor to the first image, then count all input units, including audio-only gaps.
        if (!vision_phase_ && !supplied) return false;
        const auto phase = vision_phase_.value_or(0);
        vision_phase_ = (phase + 1) % vision_stride_;
        return supplied && (force_select || phase == 0);
    }

    Lane& lane(Stage stage) { return stage == Stage::Encode ? encode_ : speech_; }
    RuntimeId id_;
    const std::vector<FileUnit>& inputs_;
    Id count_;
    std::vector<std::int16_t> capture_;
    UnitFlags capture_flags_;
    std::vector<std::uint8_t> capture_image_;
    int capture_max_slice_nums_ = 1;
    std::string capture_text_;
    DuplexSession session_;
    bool streaming_;
    bool overlap_encode_;
    int vision_stride_;
    od_vision_frame_status vision_frame_ = OD_VISION_FRAME_NONE;
    std::optional<int> vision_phase_;
    bool force_listen_ = false;
    float listen_prob_scale_ = 1.0f;
    std::atomic_bool vocoder_started_{};
    std::optional<Encoded> encoded_;
    Payload payload_;
    Id payload_id_ = 0;
    Id tail_id_ = 0;
    Epoch epoch_ = 1;
    std::array<Id, 4> last_id_{};
    // Join both before destroying storage or the engine if unwinding.
    Lane speech_, encode_;
};

} // namespace omni::staged
