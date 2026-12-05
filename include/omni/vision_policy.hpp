#pragma once

#include <cstdint>

namespace omni {

enum class VisionTier { AudioOnly, Throttled, Full };
enum class PressureLevel { Nominal, Fair, Serious, Critical };
enum class VisionReason {
    User, SpeakThrottle, SpeakRestore, IdleUnload, IdleReload,
    PressureFair, PressureSerious, PressureCritical, PressureRecover,
};

const char* to_string(VisionReason reason);

struct VisionPolicyConfig {
    bool auto_throttle_while_speaking = false;
    int throttled_stride = 3;
    std::uint32_t idle_unload_units = 0;
};

struct VisionDetail {
    VisionTier requested_tier = VisionTier::AudioOnly;
    int requested_stride = 0;
    VisionTier effective_tier = VisionTier::AudioOnly;
    int effective_stride = 0;
    PressureLevel pressure = PressureLevel::Nominal;
    VisionReason reason = VisionReason::User;
    bool operator==(const VisionDetail&) const = default;
};

// Pure owner-thread policy. The caller commits a copy at the Encode barrier,
// after successfully realizing its effective stride and physical residency.
class VisionPolicy {
public:
    static int normalized_stride(VisionTier tier, int stride);
    void request(VisionTier tier, int stride);
    void configure(VisionPolicyConfig config);
    void set_pressure(PressureLevel pressure);
    void set_speaking(bool speaking);
    void admit(bool has_image, bool physically_loaded);
    const VisionDetail& detail() const { return detail_; }
    // The policy has no Resume action, including on pressure recovery.
    bool request_suspend(bool active) const { return active && detail_.pressure == PressureLevel::Critical; }

private:
    void update(VisionDetail next, VisionReason cause);

    VisionDetail detail_;
    VisionPolicyConfig config_;
    std::uint32_t consecutive_no_image_ = 0;
    bool speaking_ = false;
    bool idle_ = false;
};

} // namespace omni
