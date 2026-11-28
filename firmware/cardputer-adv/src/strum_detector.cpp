#include "strum_detector.h"

#include <algorithm>

namespace {
constexpr uint32_t kMaxSampleGapMs = 40;
constexpr uint32_t kDebounceMs = 90;
constexpr uint8_t kSamplesToRearm = 4;
}

StrumDetector::StrumDetector(float trigger_dps) : trigger_dps_(trigger_dps) {}

void StrumDetector::reset() {
    first_fast_sample_dps_ = 0.0f;
    still_samples_ = 0;
    sampled_ = false;
    armed_ = false;
    strummed_ = false;
}

uint32_t StrumDetector::update(uint32_t now_ms, float down_dps) {
    if (sampled_ && now_ms - last_sample_ms_ > kMaxSampleGapMs) {
        reset();
    }
    sampled_ = true;
    last_sample_ms_ = now_ms;

    if (down_dps >= -kStillDps && down_dps <= kStillDps) {
        first_fast_sample_dps_ = 0.0f;
        if (still_samples_ < kSamplesToRearm) {
            ++still_samples_;
        }
        if (still_samples_ == kSamplesToRearm &&
            (!strummed_ || now_ms - last_strum_ms_ >= kDebounceMs)) {
            armed_ = true;
        }
        return 0;
    }

    still_samples_ = 0;
    if (!armed_ || !(down_dps >= trigger_dps_)) {
        first_fast_sample_dps_ = 0.0f;
        return 0;
    }
    if (first_fast_sample_dps_ == 0.0f) {
        first_fast_sample_dps_ = down_dps;
        return 0;
    }

    // Approximate the time to sweep 18 degrees at the faster of the two samples.
    const float speed_dps = std::max(first_fast_sample_dps_, down_dps);
    const float duration_ms = std::max(16.0f, std::min(110.0f, 18000.0f / speed_dps));
    first_fast_sample_dps_ = 0.0f;
    armed_ = false;
    strummed_ = true;
    last_strum_ms_ = now_ms;
    return static_cast<uint32_t>(duration_ms + 0.5f);
}
