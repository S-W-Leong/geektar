#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../../../pods/common/airguitar_proto.h"

constexpr size_t kKube32HeaderBytes = 24;
constexpr size_t kKube32CrcBytes = 2;
constexpr size_t kStrumFrameCapacity = kKube32HeaderBytes + AG_MAX_PAYLOAD_BYTES + kKube32CrcBytes;

size_t encodeStrumFrame(uint8_t (&frame)[kStrumFrameCapacity], uint32_t sequence,
                       int64_t timestamp_ms, uint32_t duration_ms);
