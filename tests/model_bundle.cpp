// Real MiniCPM-o probe, launched by verify_native_audio.py with PCM16LE units.
#include "engine.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace omni::staged;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

std::vector<std::int16_t> read_unit(const char* path) {
    std::array<unsigned char, 2 * capture_rate> bytes;
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
        file.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("expected one second of PCM16LE");
    }
    std::vector<std::int16_t> samples(capture_rate);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<std::int16_t>(bytes[2 * i] | (bytes[2 * i + 1] << 8));
    }
    return samples;
}

struct Reply {
    std::string text;
    std::size_t frames = 0;
    bool operator==(const Reply&) const = default;
};

std::vector<Reply> run(DuplexSession& session, const std::vector<std::vector<std::int16_t>>& media) {
    std::vector<Reply> replies;
    for (std::size_t i = 0; i < media.size(); ++i) {
        auto encoded = session.encode(media[i]);
        auto decoded = session.decode(encoded, i + 1 == media.size());
        const auto frames = decoded.speaks ? session.waveform(session.synthesize(decoded), nullptr).samples.size() : 0;
        replies.push_back({std::move(decoded.text), frames});
    }
    return replies;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc < 5) throw std::invalid_argument("usage: omni_bundle_probe MODEL VOICE PCM_UNIT PCM_UNIT ...");
    std::vector<std::vector<std::int16_t>> media;
    for (int i = 3; i < argc; ++i) media.push_back(read_unit(argv[i]));

    const auto dir = fs::path(argv[1]).parent_path();
    ModelBundle bundle({.model = argv[1], .audio_model = (dir / "audio/MiniCPM-o-4_5-audio-F16.gguf").string(),
                        .tts_model = (dir / "tts/MiniCPM-o-4_5-tts-F16.gguf").string(), .voice = argv[2]});
    const SessionConfig config{.startup_listen = 1, .streaming = false};
    std::vector<Reply> first;
    int prefix;
    {
        DuplexSession session(bundle, config);
        prefix = session.kv_system_tokens();
        bool refused = false;
        try { DuplexSession competing(bundle, config); }
        catch (const std::logic_error&) { refused = true; }
        if (!refused) throw std::runtime_error("live session did not hold an exclusive lease");
        first = run(session, media);
    }

    const auto start = Clock::now();
    {
        DuplexSession session(bundle, config);
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (prefix <= 0 || session.kv_system_tokens() != prefix) throw std::runtime_error("system KV prefix not restored");
        if (!first.front().text.empty() || first.front().frames ||
            std::none_of(first.begin(), first.end(), [](const Reply& reply) { return reply.frames > 0; })) {
            throw std::runtime_error("probe did not exercise startup Listen followed by a reply");
        }
        if (run(session, media) != first) throw std::runtime_error("clean session did not reproduce decisions and PCM lengths");
        std::cout << "PASS two sessions on one bundle: second_ready_ms=" << ms << " system_tokens=" << prefix << '\n';
    }
    auto custom = config;
    custom.system_prompt = "Listen. Respond succinctly, and choose only English words when you speak to the user.";
    DuplexSession session(bundle, custom);
    if (session.kv_system_tokens() == prefix) throw std::runtime_error("custom prompt did not change the system KV prefix");
    std::cout << "PASS custom prompt changes the system KV prefix\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "omni_bundle_probe: " << error.what() << '\n';
    return 1;
}
