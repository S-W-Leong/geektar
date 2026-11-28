#include "strum_packet.h"

#include <cstring>

namespace {
constexpr uint8_t kKube32Version = 1;
constexpr uint8_t kFirstAndLastFragment = 0x06;
constexpr char kSender[] = "cardputer-adv";

void writeLe16(uint8_t* dest, uint16_t value) {
    dest[0] = static_cast<uint8_t>(value);
    dest[1] = static_cast<uint8_t>(value >> 8);
}

void writeLe32(uint8_t* dest, uint32_t value) {
    writeLe16(dest, static_cast<uint16_t>(value));
    writeLe16(dest + 2, static_cast<uint16_t>(value >> 16));
}

uint32_t fnv1a32(const char* text) {
    uint32_t hash = 0x811c9dc5u;
    for (; *text; ++text) {
        hash ^= static_cast<uint8_t>(*text);
        hash *= 0x01000193u;
    }
    return hash;
}

uint16_t crc16Ccitt(const uint8_t* data, size_t size) {
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = static_cast<uint16_t>((crc << 1) ^ ((crc & 0x8000u) ? 0x1021u : 0u));
        }
    }
    return crc;
}
}

size_t encodeStrumFrame(uint8_t (&frame)[kStrumFrameCapacity], uint32_t sequence,
                        int64_t timestamp_ms, uint32_t duration_ms) {
    const ag_strum_msg_t event = {sequence, timestamp_ms, duration_ms};
    char* payload = reinterpret_cast<char*>(frame + kKube32HeaderBytes);
    const uint32_t payload_size = ag_encode_strum(payload, AG_MAX_PAYLOAD_BYTES + 1, &event);
    if (payload_size == 0) {
        return 0;
    }

    // The K32C UDP header matches scripts/airguitar_sse_bridge.py.
    std::memcpy(frame, "K32C", 4);
    frame[4] = kKube32Version;
    frame[5] = kFirstAndLastFragment;
    writeLe16(frame + 6, static_cast<uint16_t>(sequence));
    writeLe32(frame + 8, fnv1a32(AG_TOPIC_STRUM));
    writeLe32(frame + 12, fnv1a32(kSender));
    writeLe32(frame + 16, 0);  // Untargeted publish
    frame[20] = 0;  // Fragment index
    frame[21] = 1;  // Fragment count
    writeLe16(frame + 22, static_cast<uint16_t>(payload_size));

    const size_t frame_size = kKube32HeaderBytes + payload_size;
    writeLe16(frame + frame_size, crc16Ccitt(frame, frame_size));
    return frame_size + kKube32CrcBytes;
}
