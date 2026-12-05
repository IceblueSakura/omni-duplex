#include "omni/vision_policy.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace omni;
using enum VisionTier;
using enum PressureLevel;
using enum VisionReason;

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " << #expr << '\n'; std::exit(1); } } while (false)

void check(const VisionPolicy& p, VisionTier tier, int stride, VisionReason reason) {
    const auto& d = p.detail();
    CHECK(d.effective_tier == tier);
    CHECK(d.effective_stride == stride);
    CHECK(d.reason == reason);
    CHECK(d.effective_tier <= d.requested_tier);
}

int main() {
    VisionPolicy defaults;
    check(defaults, AudioOnly, 0, User);
    defaults.request(Full, 3);
    defaults.set_speaking(true);
    for (int i = 0; i < 40; ++i) defaults.admit(false, true);
    check(defaults, Full, 1, User);

    for (const auto requested : {AudioOnly, Throttled, Full}) {
        for (const bool adaptive : {false, true}) {
            for (const bool speaking : {false, true}) {
                for (const bool idle : {false, true}) {
                    for (const auto pressure : {Nominal, Fair, Serious, Critical}) {
                        VisionPolicy p;
                        p.request(requested, 5);
                        p.configure({adaptive, 4, 2});
                        p.set_speaking(speaking);
                        if (idle) {
                            p.admit(false, requested != AudioOnly);
                            p.admit(false, requested != AudioOnly);
                        }
                        p.set_pressure(pressure);
                        const auto& d = p.detail();
                        CHECK(d.requested_tier == requested);
                        CHECK(d.requested_stride == (requested == Full ? 1 : requested == Throttled ? 5 : 0));
                        CHECK(d.pressure == pressure);
                        const auto tier = idle || pressure >= Serious ? AudioOnly
                            : requested == Full && (pressure == Fair || (adaptive && speaking)) ? Throttled : requested;
                        const auto reason = pressure == Critical ? PressureCritical : pressure == Serious ? PressureSerious
                            : pressure == Fair ? PressureFair : idle && requested != AudioOnly ? IdleUnload
                            : adaptive && speaking && requested == Full ? SpeakThrottle : User;
                        check(p, tier, tier == Full ? 1 : tier == Throttled ? (requested == Full ? 4 : 5) : 0, reason);
                        CHECK(p.request_suspend(true) == (pressure == Critical));
                        CHECK(!p.request_suspend(false));
                    }
                }
            }
        }
    }

    VisionPolicy p;
    p.request(Full, 3);
    p.configure({true, 3, 2});
    p.set_speaking(true);
    check(p, Throttled, 3, SpeakThrottle);
    p.set_speaking(false);
    check(p, Full, 1, SpeakRestore);
    p.set_speaking(true);
    p.admit(false, true);
    p.admit(true, true); // Even frames skipped by stride reset idle accounting.
    p.admit(false, true);
    check(p, Throttled, 3, SpeakThrottle);
    p.admit(false, true);
    check(p, AudioOnly, 0, IdleUnload);
    p.set_speaking(false);
    p.admit(false, false);
    p.request(Full, 3); // An idempotent request does not wake VPM.
    check(p, AudioOnly, 0, IdleUnload);
    p.set_pressure(Serious);
    p.admit(true, false);
    check(p, AudioOnly, 0, PressureSerious);
    p.set_pressure(Fair);
    check(p, AudioOnly, 0, PressureFair);
    p.admit(true, false);
    check(p, Throttled, 3, IdleReload);
    p.set_speaking(true);
    p.configure({true, 5, 2});
    check(p, Throttled, 5, PressureFair); // Fair, not speech, owns the stride.
    p.admit(false, true);
    p.admit(false, true);
    check(p, Throttled, 5, PressureFair); // Fair keeps the now-resident VPM warm.
    p.set_speaking(false);
    p.set_pressure(Nominal);
    check(p, Full, 1, PressureRecover);
    p.admit(false, true);
    check(p, AudioOnly, 0, IdleUnload);
    p.admit(true, false);
    check(p, Full, 1, IdleReload);

    p.set_pressure(Critical);
    bool active = true;
    if (p.request_suspend(active)) active = false; // Simulated completed drain.
    CHECK(!active);
    p.set_pressure(Nominal);
    check(p, Full, 1, PressureRecover);
    CHECK(!p.request_suspend(active));
    // A policy transition only returns vision state/a suspend request. An
    // explicit runtime Resume is the only transition that can set Active.
    CHECK(!active);

    for (const int bad_stride : {1, 31}) {
        try { p.configure({true, bad_stride, 0}); CHECK(false); }
        catch (const std::invalid_argument&) {}
        try { p.request(Throttled, bad_stride); CHECK(false); }
        catch (const std::invalid_argument&) {}
    }
    check(p, Full, 1, PressureRecover);
    std::cout << "PASS vision policy matrix, speak/idle, pressure caps and explicit resume boundary\n";
}
