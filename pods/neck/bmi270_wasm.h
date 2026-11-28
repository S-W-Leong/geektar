/*
 * bmi270_wasm.h - Freestanding BMI270 6-axis IMU I2C driver for kube32 Wasm pods.
 *
 * Talks directly to the onboard BMI270 on ESP-Mosaico I2C0 (default bus 0,
 * 7-bit address 0x69) using esp32_i2c_write / esp32_i2c_read.
 *
 * On first init after power-on, uploads the official 8192-byte Bosch BMI270
 * config file (managed_components/espressif__bmi270_sensor/firmware/bmi270_image.h)
 * in 32-byte chunks if INTERNAL_STATUS indicates config is not yet loaded.
 *
 * Sensor configuration:
 *   - Accelerometer: 100 Hz ODR, normal avg4 filter, +/-4g range
 *                    (1 LSB = 4.0 * 9.80665 / 32768 m/s^2)
 *   - Gyroscope:     100 Hz ODR, normal filter (perf opt), +/-500 dps range
 *                    (1 LSB = (500.0 * pi / 180.0) / 32768 rad/s)
 */
#ifndef AIRGUITAR_BMI270_WASM_H
#define AIRGUITAR_BMI270_WASM_H

#include <stdint.h>
#include "k32_app_abi.h"
#include "bmi270_image.h"

#define BMI270_DEFAULT_BUS        0u
#define BMI270_DEFAULT_ADDR       0x69u
#define BMI270_EXPECTED_CHIP_ID   0x24u

#define BMI270_REG_CHIP_ID        0x00u
#define BMI270_REG_ACC_X_LSB      0x0Cu
#define BMI270_REG_INTERNAL_STAT  0x21u
#define BMI270_REG_ACC_CONF       0x40u
#define BMI270_REG_ACC_RANGE      0x41u
#define BMI270_REG_GYR_CONF       0x42u
#define BMI270_REG_GYR_RANGE      0x43u
#define BMI270_REG_INIT_CTRL      0x59u
#define BMI270_REG_INIT_ADDR_0    0x5Bu
#define BMI270_REG_INIT_DATA      0x5Eu
#define BMI270_REG_PWR_CONF       0x7Cu
#define BMI270_REG_PWR_CTRL       0x7Du
#define BMI270_REG_CMD            0x7Eu

/* Scale factors matching ACC_RANGE=0x01 (+/-4g) and GYR_RANGE=0x02 (+/-500 dps) */
#define BMI270_GRAVITY_MS2        9.80665f
#define BMI270_ACC_4G_SCALE_MS2   (4.0f * BMI270_GRAVITY_MS2 / 32768.0f)
#define BMI270_GYR_500_SCALE_RADS (500.0f * 0.01745329252f / 32768.0f)

typedef struct {
    uint32_t bus;
    uint8_t  addr;
    uint8_t  chip_id;
    uint8_t  ready;
    uint8_t  config_uploaded;
    int32_t  last_rc;
} bmi270_wasm_t;

static int32_t bmi270_reg_write8(const bmi270_wasm_t* dev, uint8_t reg, uint8_t val) {
    uint8_t buf[2];
    buf[0] = reg;
    buf[1] = val;
    int32_t r = esp32_i2c_write(dev->bus, dev->addr, buf, 2u);
    return r == 2 ? 0 : (r < 0 ? r : K32_ERR_IO);
}

static int32_t bmi270_reg_read(const bmi270_wasm_t* dev, uint8_t reg, uint8_t* out, uint32_t len) {
    int32_t r = esp32_i2c_write(dev->bus, dev->addr, &reg, 1u);
    if (r != 1) return r < 0 ? r : K32_ERR_IO;
    r = esp32_i2c_read(dev->bus, dev->addr, out, len);
    return r == (int32_t)len ? 0 : (r < 0 ? r : K32_ERR_IO);
}

static int32_t bmi270_upload_config(bmi270_wasm_t* dev) {
    int32_t rc;
    uint8_t tx[1u + 32u];
    uint8_t addr_cmd[3];

    /* Disable advanced power save before config upload */
    rc = bmi270_reg_write8(dev, BMI270_REG_PWR_CONF, 0x00u);
    if (rc < 0) return rc;
    esp32_delay_ms(1u);

    /* Prepare config load */
    rc = bmi270_reg_write8(dev, BMI270_REG_INIT_CTRL, 0x00u);
    if (rc < 0) return rc;

    const uint32_t total = (uint32_t)sizeof(bmi270_config_file);
    for (uint32_t off = 0u; off < total; off += 32u) {
        uint32_t chunk = total - off;
        if (chunk > 32u) chunk = 32u;

        /* INIT_ADDR_0 (bits 3:0) and INIT_ADDR_1 (bits 11:4) hold word offset (off / 2) */
        uint32_t word_off = off >> 1;
        addr_cmd[0] = BMI270_REG_INIT_ADDR_0;
        addr_cmd[1] = (uint8_t)(word_off & 0x0Fu);
        addr_cmd[2] = (uint8_t)((word_off >> 4) & 0xFFu);
        int32_t wr = esp32_i2c_write(dev->bus, dev->addr, addr_cmd, 3u);
        if (wr != 3) return wr < 0 ? wr : K32_ERR_IO;

        tx[0] = BMI270_REG_INIT_DATA;
        for (uint32_t i = 0u; i < chunk; i++) {
            tx[1u + i] = bmi270_config_file[off + i];
        }
        wr = esp32_i2c_write(dev->bus, dev->addr, tx, 1u + chunk);
        if (wr != (int32_t)(1u + chunk)) return wr < 0 ? wr : K32_ERR_IO;
    }

    /* Finalize config load */
    rc = bmi270_reg_write8(dev, BMI270_REG_INIT_CTRL, 0x01u);
    if (rc < 0) return rc;

    /* Wait for internal status message == 0x01 (init_ok) */
    esp32_delay_ms(20u);
    for (uint32_t tries = 0u; tries < 12u; tries++) {
        uint8_t st = 0u;
        rc = bmi270_reg_read(dev, BMI270_REG_INTERNAL_STAT, &st, 1u);
        if (rc < 0) return rc;
        if ((st & 0x0Fu) == 0x01u) {
            dev->config_uploaded = 1u;
            return 0;
        }
        esp32_delay_ms(15u);
    }
    return K32_ERR_TIMEOUT;
}

static int32_t bmi270_wasm_init(bmi270_wasm_t* dev, uint32_t bus, uint8_t addr) {
    dev->bus = bus;
    dev->addr = addr;
    dev->chip_id = 0u;
    dev->ready = 0u;
    dev->config_uploaded = 0u;
    dev->last_rc = 0;

    uint8_t id = 0u;
    int32_t rc = bmi270_reg_read(dev, BMI270_REG_CHIP_ID, &id, 1u);
    if (rc < 0) {
        dev->last_rc = rc;
        return rc;
    }
    dev->chip_id = id;
    if (id != BMI270_EXPECTED_CHIP_ID) {
        dev->last_rc = K32_ERR_NODEV;
        return K32_ERR_NODEV;
    }

    /* Check if BMI270 config firmware is already active */
    uint8_t st = 0u;
    rc = bmi270_reg_read(dev, BMI270_REG_INTERNAL_STAT, &st, 1u);
    if (rc < 0) {
        dev->last_rc = rc;
        return rc;
    }
    if ((st & 0x0Fu) != 0x01u) {
        rc = bmi270_upload_config(dev);
        if (rc < 0) {
            dev->last_rc = rc;
            return rc;
        }
    }

    /* Disable advanced power save during sensor configuration */
    rc = bmi270_reg_write8(dev, BMI270_REG_PWR_CONF, 0x00u);
    if (rc < 0) { dev->last_rc = rc; return rc; }
    esp32_delay_ms(1u);

    /* ACC_CONF: filter_perf=1 (bit7), bwp=NORMAL_AVG4 (2<<4), odr=100Hz (0x08) -> 0xA8 */
    rc = bmi270_reg_write8(dev, BMI270_REG_ACC_CONF, 0xA8u);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    /* ACC_RANGE: +/-4g -> 0x01 */
    rc = bmi270_reg_write8(dev, BMI270_REG_ACC_RANGE, 0x01u);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    /* GYR_CONF: filter_perf=1 (bit7), noise_perf=1 (bit6), bwp=NORMAL (2<<4), odr=100Hz (0x08) -> 0xE8 */
    rc = bmi270_reg_write8(dev, BMI270_REG_GYR_CONF, 0xE8u);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    /* GYR_RANGE: +/-500 dps -> 0x02 */
    rc = bmi270_reg_write8(dev, BMI270_REG_GYR_RANGE, 0x02u);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    /* PWR_CTRL: temp_en (0x08) | acc_en (0x04) | gyr_en (0x02) = 0x0E */
    rc = bmi270_reg_write8(dev, BMI270_REG_PWR_CTRL, 0x0Eu);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    /* PWR_CONF: fifo_self_wake_up=1 (0x02), adv_power_save=0 (stay in performance mode) */
    rc = bmi270_reg_write8(dev, BMI270_REG_PWR_CONF, 0x02u);
    if (rc < 0) { dev->last_rc = rc; return rc; }

    esp32_delay_ms(5u);
    dev->ready = 1u;
    dev->last_rc = 0;
    return 0;
}

/* Single atomic 12-byte burst read of ACC(X,Y,Z) + GYR(X,Y,Z). */
static int32_t bmi270_wasm_read(bmi270_wasm_t* dev,
                                float* ax_ms2, float* ay_ms2, float* az_ms2,
                                float* gx_rads, float* gy_rads, float* gz_rads) {
    if (!dev->ready) return K32_ERR_NODEV;
    uint8_t raw[12];
    int32_t rc = bmi270_reg_read(dev, BMI270_REG_ACC_X_LSB, raw, 12u);
    if (rc < 0) {
        dev->last_rc = rc;
        return rc;
    }
    int16_t ax = (int16_t)((uint16_t)raw[0]  | ((uint16_t)raw[1]  << 8));
    int16_t ay = (int16_t)((uint16_t)raw[2]  | ((uint16_t)raw[3]  << 8));
    int16_t az = (int16_t)((uint16_t)raw[4]  | ((uint16_t)raw[5]  << 8));
    int16_t gx = (int16_t)((uint16_t)raw[6]  | ((uint16_t)raw[7]  << 8));
    int16_t gy = (int16_t)((uint16_t)raw[8]  | ((uint16_t)raw[9]  << 8));
    int16_t gz = (int16_t)((uint16_t)raw[10] | ((uint16_t)raw[11] << 8));

    *ax_ms2  = (float)ax * BMI270_ACC_4G_SCALE_MS2;
    *ay_ms2  = (float)ay * BMI270_ACC_4G_SCALE_MS2;
    *az_ms2  = (float)az * BMI270_ACC_4G_SCALE_MS2;
    *gx_rads = (float)gx * BMI270_GYR_500_SCALE_RADS;
    *gy_rads = (float)gy * BMI270_GYR_500_SCALE_RADS;
    *gz_rads = (float)gz * BMI270_GYR_500_SCALE_RADS;
    dev->last_rc = 0;
    return 0;
}

#endif /* AIRGUITAR_BMI270_WASM_H */
