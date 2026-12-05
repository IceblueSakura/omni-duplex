#include "omni/vision_policy.hpp"

#include <algorithm>
#include <stdexcept>

namespace omni {

const char* to_string(VisionReason reason) {
    switch (reason) {
        case VisionReason::User: return "user";
        case VisionReason::SpeakThrottle: return "speak_throttle";
        case VisionReason::SpeakRestore: return "speak_restore";
        case VisionReason::IdleUnload: return "idle_unload";
        case VisionReason::IdleReload: return "idle_reload";
        case VisionReason::PressureFair: return "pressure_fair";
        case VisionReason::PressureSerious: return "pressure_serious";
        case VisionReason::PressureCritical: return "pressure_critical";
        case VisionReason::PressureRecover: return "pressure_recover";
    }
    throw std::logic_error("unknown vision reason");
}

int VisionPolicy::normalized_stride(VisionTier tier, int stride) {
    switch (tier) {
        case VisionTier::AudioOnly: return 0;
        case VisionTier::Full: return 1;
        case VisionTier::Throttled:
            if (stride >= 2 && stride <= 30) return stride;
            throw std::invalid_argument("throttled vision stride must be 2..30");
    }
    throw std::invalid_argument("unknown vision tier");
}

void VisionPolicy::request(VisionTier tier, int stride) {
    auto next = detail_;
    next.requested_stride = normalized_stride(tier, stride);
    next.requested_tier = tier;
    if (tier != detail_.requested_tier || next.requested_stride != detail_.requested_stride) {
        idle_ = false;
        consecutive_no_image_ = 0;
    }
    update(next, VisionReason::User);
}

void VisionPolicy::configure(VisionPolicyConfig config) {
    normalized_stride(VisionTier::Throttled, config.throttled_stride);
    if (config.idle_unload_units != config_.idle_unload_units) consecutive_no_image_ = 0;
    if (config.idle_unload_units == 0) idle_ = false;
    const auto cause = detail_.pressure == PressureLevel::Fair ? VisionReason::PressureFair
        : config.auto_throttle_while_speaking && speaking_ ? VisionReason::SpeakThrottle
        : config_.auto_throttle_while_speaking && speaking_ ? VisionReason::SpeakRestore : VisionReason::User;
    config_ = config;
    update(detail_, cause);
}

void VisionPolicy::set_pressure(PressureLevel pressure) {
    auto next = detail_;
    next.pressure = pressure;
    VisionReason cause;
    switch (pressure) {
        case PressureLevel::Nominal: cause = VisionReason::PressureRecover; break;
        case PressureLevel::Fair: cause = VisionReason::PressureFair; break;
        case PressureLevel::Serious: cause = VisionReason::PressureSerious; break;
        case PressureLevel::Critical: cause = VisionReason::PressureCritical; break;
        default: throw std::invalid_argument("unknown pressure level");
    }
    if (pressure >= PressureLevel::Serious) consecutive_no_image_ = 0;
    update(next, cause);
}

void VisionPolicy::set_speaking(bool speaking) {
    speaking_ = speaking;
    update(detail_, speaking ? VisionReason::SpeakThrottle : VisionReason::SpeakRestore);
}

void VisionPolicy::admit(bool has_image, bool physically_loaded) {
    if (has_image) {
        consecutive_no_image_ = 0;
        if (idle_ && detail_.requested_tier != VisionTier::AudioOnly && detail_.pressure < PressureLevel::Serious) {
            idle_ = false;
            update(detail_, VisionReason::IdleReload);
        }
    } else if (physically_loaded && config_.idle_unload_units != 0) {
        if (consecutive_no_image_ < config_.idle_unload_units) ++consecutive_no_image_;
        // Fair keeps a resident VPM warm. It does not wake an already idle VPM.
        if (consecutive_no_image_ == config_.idle_unload_units && detail_.pressure == PressureLevel::Nominal) {
            idle_ = true;
            update(detail_, VisionReason::IdleUnload);
        }
    }
}

void VisionPolicy::update(VisionDetail next, VisionReason cause) {
    next.effective_tier = next.requested_tier;
    next.effective_stride = next.requested_stride;
    if (next.pressure >= PressureLevel::Serious || idle_) {
        next.effective_tier = VisionTier::AudioOnly;
        next.effective_stride = 0;
    } else if (next.pressure == PressureLevel::Fair && next.requested_tier != VisionTier::AudioOnly) {
        next.effective_tier = VisionTier::Throttled;
        next.effective_stride = std::max(next.requested_stride, config_.throttled_stride);
    } else if (speaking_ && config_.auto_throttle_while_speaking && next.requested_tier == VisionTier::Full) {
        next.effective_tier = VisionTier::Throttled;
        next.effective_stride = config_.throttled_stride;
    }
    if (next != detail_) {
        next.reason = cause;
        detail_ = next;
    }
}

} // namespace omni
