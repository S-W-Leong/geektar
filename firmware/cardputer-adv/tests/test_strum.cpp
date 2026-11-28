#include "../src/strum_detector.h"
#include "../src/strum_packet.h"

#include <cassert>
#include <cstdio>
#include <cstring>

static void holdStill(StrumDetector& detector, uint32_t start_ms) {
    for (uint32_t offset = 0; offset <= 30; offset += 10) {
        assert(detector.update(start_ms + offset, 5.0f) == 0);
    }
}

static void playsOneEventPerStroke() {
    StrumDetector detector(200.0f);
    holdStill(detector, 0);
    assert(detector.update(40, 240.0f) == 0);
    const uint32_t duration = detector.update(50, 310.0f);
    assert(duration >= 16 && duration <= 110);

    for (uint32_t now_ms = 60; now_ms <= 180; now_ms += 10) {
        assert(detector.update(now_ms, 270.0f) == 0);
    }
    holdStill(detector, 190);
    assert(detector.update(230, 640.0f) == 0);
    const uint32_t faster_duration = detector.update(240, 680.0f);
    assert(faster_duration >= 16 && faster_duration < duration);
}

static void ignoresRestAndReturnMotion() {
    StrumDetector detector(200.0f);
    assert(detector.update(0, 300.0f) == 0);
    assert(detector.update(10, 280.0f) == 0);
    holdStill(detector, 20);
    assert(detector.update(60, -310.0f) == 0);
    assert(detector.update(70, -360.0f) == 0);
    assert(detector.update(80, 220.0f) == 0);  // Isolated high reading
    assert(detector.update(90, 30.0f) == 0);
    assert(detector.update(100, 210.0f) == 0);
    assert(detector.update(110, 190.0f) == 0);
    assert(detector.update(120, 70.0f) == 0);
}

static void ignoresBounceDuringDebounce() {
    StrumDetector detector(200.0f);
    holdStill(detector, 0);
    assert(detector.update(40, 250.0f) == 0);
    assert(detector.update(50, 260.0f) > 0);
    holdStill(detector, 60);
    assert(detector.update(100, 300.0f) == 0);
    assert(detector.update(110, 300.0f) == 0);
    holdStill(detector, 120);
    assert(detector.update(160, 300.0f) == 0);
    assert(detector.update(170, 300.0f) > 0);
}

static void requiresFreshRestAfterMissingSamplesOrDisconnect() {
    StrumDetector detector(200.0f);
    holdStill(detector, 0);
    assert(detector.update(40, 250.0f) == 0);
    assert(detector.update(140, 300.0f) == 0);
    assert(detector.update(150, 300.0f) == 0);
    holdStill(detector, 160);

    detector.reset();
    assert(detector.update(200, 300.0f) == 0);
    assert(detector.update(210, 300.0f) == 0);
    holdStill(detector, 220);
    assert(detector.update(260, 280.0f) == 0);
    assert(detector.update(270, 300.0f) > 0);
}

static void publishesTheCameraEventInAKube32Frame() {
    uint8_t frame[kStrumFrameCapacity];
    const char payload[] = R"({"v":1,"seq":1073816389,"t_atom":4294967338,"dur":30})";
    // Fixture from scripts/airguitar_sse_bridge.py make_k32c_frame().
    const uint8_t header[] = {
        0x4b, 0x33, 0x32, 0x43, 0x01, 0x06, 0x45, 0x23,
        0x3e, 0x4e, 0xc3, 0x94, 0x0b, 0x81, 0xf2, 0xe5,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x35, 0x00,
    };
    const uint8_t crc[] = {0x1c, 0x09};
    const size_t payload_size = sizeof(payload) - 1;
    const size_t size = encodeStrumFrame(frame, 1073816389u, 4294967338LL, 30u);
    assert(size == sizeof(header) + payload_size + sizeof(crc));
    assert(std::memcmp(frame, header, sizeof(header)) == 0);
    assert(std::memcmp(frame + sizeof(header), payload, payload_size) == 0);
    assert(std::memcmp(frame + size - sizeof(crc), crc, sizeof(crc)) == 0);
}

int main() {
    playsOneEventPerStroke();
    ignoresRestAndReturnMotion();
    ignoresBounceDuringDebounce();
    requiresFreshRestAfterMissingSamplesOrDisconnect();
    publishesTheCameraEventInAKube32Frame();
    std::puts("Cardputer-Adv strum and kube32 frame tests passed");
}
