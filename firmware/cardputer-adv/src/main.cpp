#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_system.h>
#include <esp_timer.h>

#include "strum_detector.h"
#include "strum_packet.h"

#if __has_include("config.local.h")
#include "config.local.h"
#else
#include "config.example.h"
#endif

namespace {
constexpr uint32_t kSampleIntervalMs = 10;
constexpr uint16_t kKube32Port = 7400;
// Use a separate sequence range from the button and camera to avoid synth deduplication.
constexpr uint32_t kSequencePrefix = 0x40000000u;
constexpr uint32_t kSequenceMask = kSequencePrefix - 1;
static_assert(kGyroAxis < 3, "Choose X (0), Y (1), or Z (2)");
static_assert(kDownstrokeSign == 1 || kDownstrokeSign == -1, "Choose +1 or -1");
static_assert(kTriggerDps > StrumDetector::kStillDps && kTriggerDps < 2000.0f,
              "Choose a threshold between the rest threshold and the BMI270 gyro limit");

StrumDetector detector(kTriggerDps);
WiFiUDP udp;
IPAddress mosaico_ip;
uint32_t sequence = 0;
uint32_t last_poll_ms = 0;
bool configured = false;
bool connected = false;

void showStatus(const char* message) {
    Serial.println(message);
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setCursor(8, 8);
    M5.Display.setTextColor(TFT_WHITE);
    M5.Display.setTextSize(2);
    M5.Display.println("Geektar strum");
    M5.Display.setCursor(8, 36);
    M5.Display.setTextSize(1);
    M5.Display.println(message);
}

bool sendStrum(uint32_t seq, int64_t timestamp_ms, uint32_t duration_ms) {
    uint8_t frame[kStrumFrameCapacity];
    const size_t size = encodeStrumFrame(frame, seq, timestamp_ms, duration_ms);
    if (size == 0 || !udp.beginPacket(mosaico_ip, kKube32Port)) {
        return false;
    }
    if (udp.write(frame, size) != size) {
        udp.stop();
        return false;
    }
    return udp.endPacket() == 1;
}
}

void setup() {
    Serial.begin(115200);
    auto board_config = M5.config();
    board_config.internal_imu = true;
    board_config.external_imu = false;
    board_config.internal_spk = false;
    board_config.internal_mic = false;
    M5.begin(board_config);

    if (M5.getBoard() != m5::board_t::board_M5CardputerADV ||
        M5.Imu.getType() != m5::imu_t::imu_bmi270) {
        showStatus("Cardputer-Adv BMI270 unavailable");
        return;
    }
    if (kWifiSsid[0] == '\0' || !mosaico_ip.fromString(kMosaicoIp)) {
        showStatus("Set Wi-Fi and Mosaico IP in config.local.h");
        return;
    }

    showStatus("Joining Wi-Fi...");
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(kWifiSsid, kWifiPassword);
    sequence = esp_random() & kSequenceMask;
    configured = true;
}

void loop() {
    if (!configured) {
        delay(100);
        return;
    }
    delay(1);
    const uint32_t poll_ms = millis();
    if (poll_ms - last_poll_ms < kSampleIntervalMs) {
        return;
    }
    last_poll_ms = poll_ms;

    const bool link_up = WiFi.status() == WL_CONNECTED;
    if (link_up != connected) {
        connected = link_up;
        detector.reset();
        showStatus(link_up ? "Wi-Fi connected. Hold still, then strum." : "Reconnecting Wi-Fi...");
        return;
    }
    if (!connected || !(M5.Imu.update() & m5::IMU_Class::sensor_mask_gyro)) {
        return;
    }

    const int64_t timestamp_ms = esp_timer_get_time() / 1000;
    const auto& gyro = M5.Imu.getImuData().gyro;
    const float down_dps = kDownstrokeSign * gyro.value[kGyroAxis];
    const uint32_t duration_ms = detector.update(static_cast<uint32_t>(timestamp_ms), down_dps);
    if (duration_ms > 0) {
        sequence = (sequence + 1) & kSequenceMask;
        const uint32_t seq = kSequencePrefix | sequence;
        const bool sent = sendStrum(seq, timestamp_ms, duration_ms);
        if (Serial) {
            Serial.printf("strum seq=%lu dur=%lu ms %s\n",
                          static_cast<unsigned long>(seq),
                          static_cast<unsigned long>(duration_ms),
                          sent ? "sent" : "UDP send failed");
        }
    }
    if (kLogGyro && Serial) {
        Serial.printf("gyro dps x=%.0f y=%.0f z=%.0f\n", gyro.x, gyro.y, gyro.z);
    }
}
