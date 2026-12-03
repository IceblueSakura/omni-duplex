#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace omni::staged {

struct EngineConfig {
    std::string model;
    std::string audio_model;
    std::string tts_model;
    std::string voice;
    std::string scratch;
    int startup_listen;
    int gpu_layers;
    std::string vocoder_device;
    bool streaming;
};

struct Encoded {
    std::vector<float> embedding;
    int positions;
};

struct Condition {
    std::vector<std::int32_t> ids;
    std::vector<float> hidden;
    int width;
};

struct Decoded {
    std::string text;
    std::vector<Condition> conditions;
    bool speaks = false;
    bool listen = false;
    bool finish_turn = false;
};

struct Tokens { std::vector<std::int32_t> values; bool final = false; };
struct Pcm { std::vector<float> samples; std::size_t windows = 0; bool final = false; };
inline constexpr int sample_rate = 24000;
inline constexpr int capture_rate = 16000;

// One mutable upstream context; callers serialize these blocking entry points.
class Engine {
public:
    explicit Engine(const EngineConfig& config);
    ~Engine();
    void enter_epoch(std::uint64_t epoch);
    Encoded encode(const std::string& wav);
    Encoded encode(const std::vector<std::int16_t>& input);
    Decoded decode(Encoded& input, bool last_input);
    Tokens synthesize(Decoded& input);
    Pcm waveform(const Tokens& input);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace omni::staged
