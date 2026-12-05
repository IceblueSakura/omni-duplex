#pragma once

#include "engine.hpp"

#include <filesystem>
#include <stdexcept>

namespace omni::staged {

inline std::string input_file(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("required file not found: " + path.string());
    return std::filesystem::absolute(path).string();
}

inline BundleConfig bundle_files(const std::filesystem::path& model, const std::filesystem::path& reference, bool vision) {
    const auto root = std::filesystem::absolute(model).parent_path();
    (void)input_file(root / "tts/MiniCPM-o-4_5-projector-F16.gguf");
    for (const auto* part : {"encoder.gguf", "flow_matching.gguf", "flow_extra.gguf", "prompt_cache.gguf", "hifigan2.gguf"}) {
        (void)input_file(root / "token2wav-gguf" / part);
    }
    return {.model = input_file(model), .audio_model = input_file(root / "audio/MiniCPM-o-4_5-audio-F16.gguf"),
            .tts_model = input_file(root / "tts/MiniCPM-o-4_5-tts-F16.gguf"), .voice = input_file(reference),
            .vision_model = (root / "vision/MiniCPM-o-4_5-vision-F16.gguf").string(), .enable_vision = vision};
}

} // namespace omni::staged
