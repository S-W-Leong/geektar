#pragma once

#include <stdint.h>

class StrumDetector {
public:
    static constexpr float kStillDps = 45.0f;

    explicit StrumDetector(float trigger_dps);
    void reset();
    // Returns the event's estimated duration in milliseconds, or 0 while tracking.
    uint32_t update(uint32_t now_ms, float down_dps);

private:
    float trigger_dps_;
    float first_fast_sample_dps_ = 0.0f;
    uint32_t last_sample_ms_ = 0;
    uint32_t last_strum_ms_ = 0;
    uint8_t still_samples_ = 0;
    bool sampled_ = false;
    bool armed_ = false;
    bool strummed_ = false;
};
