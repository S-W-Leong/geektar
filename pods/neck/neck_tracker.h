/*
 * neck_tracker.h - Rotation-adjusted 1-axis guitar neck tracker (device-local X).
 *
 * Physics & signal processing pipeline:
 *   1. Mahony 6-DOF quaternion AHRS fuses BMI270 gyroscope + accelerometer to
 *      track the 3D gravity vector g_body in the device's own body frame.
 *      Translation-aware accelerometer gating reduces accel feedback weight
 *      whenever ||a_meas|| deviates from 1g OR when linear acceleration is
 *      present without corresponding angular velocity, so horizontal neck
 *      slides never trick the Mahony filter into tilting g_body.
 *   2. Subtract g_body from raw accelerometer to recover true linear
 *      acceleration in device body frame:
 *          a_lin_x = a_meas_x - g_body_x - bias_ax
 *      Regardless of how the user holds or rotates ESP-Mosaico (flat, tilted
 *      45 deg, vertical 90 deg, upside down), stationary a_lin_x == 0 and
 *      sliding along the device's local X axis yields pure linear acceleration.
 *   3. Calibration (first AtomS3 Lite click or HUD tap) snaps the quaternion
 *      directly to current gravity, captures g_ref and gyro bias, zeros linear
 *      accel bias, resets x_mm = 0, vx = 0, fret = 0, and marks calibrated = 1.
 *   4. Trapezoidal integration of deadzoned a_lin_x with Zero-Velocity Update
 *      (ZUPT) when stationary and gentle velocity damping prevents drift.
 *      Displacement x_mm is signed in [-neck_max_mm, +neck_max_mm] so sliding
 *      in either +X or -X from the calibrated reference works naturally
 *      regardless of 180 deg board orientation; fret maps from |x_filt_mm|.
 *   5. 1-Euro low-pass filter on x_mm + Schmitt-trigger hysteresis (65%/35%
 *      deadband around every fret boundary k + 0.5) guarantees zero chatter.
 *   6. 40 ms lookback ring buffer protects fret readout during strum impact.
 */
#ifndef AIRGUITAR_NECK_TRACKER_H
#define AIRGUITAR_NECK_TRACKER_H

#include <stdint.h>
#include "../common/airguitar_proto.h"

/* Default geometry & tuning constants */
#define NT_DEFAULT_MM_PER_FRET   25.0f    /* 20 frets * 25 mm = 500 mm comfortable air neck */
#define NT_GRAVITY_DEFAULT       9.80665f

/* Mahony AHRS gains: gyro drives fast rotations; slow accel correction avoids
 * mistaking horizontal linear slides for gravity tilt. */
#define NT_MAHONY_KP             0.45f
#define NT_MAHONY_KI             0.02f

/* ZUPT & deadzone thresholds (tuned to real ESP-Mosaico BMI270 ~0.02 m/s^2 RMS noise) */
#define NT_ACCEL_DEADZONE_MS2    0.10f    /* 5x above BMI270 noise floor */
#define NT_ZUPT_GYRO_RADS        0.15f    /* stationary gyro norm threshold */
#define NT_ZUPT_ALIN_X_MS2       0.18f    /* stationary local-X linear accel threshold */
#define NT_ZUPT_ALIN_NORM_MS2    0.38f    /* stationary total linear accel threshold */
#define NT_ZUPT_HOLD_MS          90.0f    /* ~4 samples @ 45 Hz -> never fires mid-slide */
#define NT_ZUPT_ZERO_MS          180.0f   /* ms stationary before vx = 0 */
#define NT_MAX_VEL_MS            2.5f     /* physical hand speed clamp (m/s) */
#define NT_VEL_DAMP_RATE         0.35f    /* mild motion damping (1/s) */

/* 1-Euro filter parameters */
#define NT_EURO_MIN_CUTOFF_HZ    2.2f
#define NT_EURO_BETA             0.02f
#define NT_EURO_D_CUTOFF_HZ      1.0f

/* Schmitt-trigger hysteresis around fret boundary k + 0.5:
 * step up at k + 0.65, step down at (k - 1) + 0.35 (deadband = 0.30 frets) */
#define NT_HYST_UP               0.65f
#define NT_HYST_DOWN             0.35f

/* Lookback ring buffer (8 slots @ ~15-25 ms = 120-200 ms history; default lookup 40 ms) */
#define NT_RING_SIZE             8u
#define NT_LOOKBACK_MS           40

typedef struct {
    int64_t t_ms;
    int32_t x_mm;
    uint8_t fret;
    uint8_t valid;
} nt_hist_sample_t;

typedef struct {
    /* Configuration */
    float mm_per_fret;
    float neck_max_mm;
    float neck_sign;         /* +1.0f or -1.0f */

    /* Orientation quaternion (world-up -> body) */
    float qw, qx, qy, qz;
    float ex_int, ey_int, ez_int;
    float g_ref;             /* calibrated gravity magnitude (m/s^2) */

    /* Estimated gravity vector in device body frame (m/s^2) */
    float gx_body, gy_body, gz_body;

    /* Calibrated sensor biases */
    float bgx, bgy, bgz;     /* gyro bias (rad/s) */
    float bax;               /* residual linear accel bias along X (m/s^2) */

    /* Latest sensor readings */
    float ax_meas, ay_meas, az_meas;
    float gx_meas, gy_meas, gz_meas;
    float a_lin_x;           /* gravity-subtracted local-X linear accel (m/s^2) */
    float prev_a_eff;        /* previous deadzoned accel for trapezoidal integration */
    uint8_t have_imu_sample;

    /* Baseline gravity captured at calibration (for logs/status) */
    float cal_gx, cal_gy, cal_gz;

    /* Kinematics along local X axis (signed: -neck_max_mm .. +neck_max_mm) */
    float vx_ms;             /* velocity along local X (m/s) */
    float x_raw_mm;          /* raw integrated displacement (mm) */
    float x_filt_mm;         /* 1-Euro filtered displacement (mm) */
    float euro_dx_hat;       /* 1-Euro filtered derivative (mm/s) */
    uint8_t euro_init;

    /* Stationary / ZUPT tracking */
    float stationary_ms;
    uint8_t is_stationary;

    /* Fret output & calibration state */
    uint8_t calibrated;
    uint8_t fret;            /* hysteresis-filtered fret 0..AG_MAX_FRET */
    uint8_t raw_fret;        /* unfiltered nearest fret 0..AG_MAX_FRET */
    uint32_t imu_samples;

    /* 40 ms lookback ring buffer */
    nt_hist_sample_t ring[NT_RING_SIZE];
    uint32_t ring_head;
} neck_tracker_t;

static inline float nt_fabsf(float x) { return x < 0.0f ? -x : x; }
static inline float nt_sqrtf(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }

static inline float nt_clampf(float x, float lo, float hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static inline float nt_euro_alpha(float cutoff_hz, float dt_s) {
    float tau = 1.0f / (6.2831853f * cutoff_hz);
    return 1.0f / (1.0f + tau / dt_s);
}

static inline void nt_update_gravity_from_q(neck_tracker_t* t) {
    float qw = t->qw, qx = t->qx, qy = t->qy, qz = t->qz;
    float ux = 2.0f * (qx * qz - qw * qy);
    float uy = 2.0f * (qw * qx + qy * qz);
    float uz = qw * qw - qx * qx - qy * qy + qz * qz;
    t->gx_body = ux * t->g_ref;
    t->gy_body = uy * t->g_ref;
    t->gz_body = uz * t->g_ref;
}

static inline void nt_normalize_q(neck_tracker_t* t) {
    float n = nt_sqrtf(t->qw * t->qw + t->qx * t->qx + t->qy * t->qy + t->qz * t->qz);
    if (n > 1e-6f) {
        float inv = 1.0f / n;
        t->qw *= inv;
        t->qx *= inv;
        t->qy *= inv;
        t->qz *= inv;
    } else {
        t->qw = 1.0f;
        t->qx = 0.0f;
        t->qy = 0.0f;
        t->qz = 0.0f;
    }
    nt_update_gravity_from_q(t);
}

/* Snap quaternion q so that body-frame up vector equals normalized (ax, ay, az). */
static inline void nt_align_to_accel(neck_tracker_t* t, float ax, float ay, float az) {
    float n = nt_sqrtf(ax * ax + ay * ay + az * az);
    if (n < 1.0f) return;
    float ux = ax / n;
    float uy = ay / n;
    float uz = az / n;

    if (uz < -0.9999f) {
        t->qw = 0.0f;
        t->qx = 1.0f;
        t->qy = 0.0f;
        t->qz = 0.0f;
    } else {
        t->qw = 1.0f + uz;
        t->qx = uy;
        t->qy = -ux;
        t->qz = 0.0f;
    }
    t->ex_int = 0.0f;
    t->ey_int = 0.0f;
    t->ez_int = 0.0f;
    nt_normalize_q(t);
}

static inline void nt_ring_push(neck_tracker_t* t, int64_t now_ms) {
    nt_hist_sample_t* s = &t->ring[t->ring_head];
    s->t_ms = now_ms;
    s->x_mm = (int32_t)(t->x_filt_mm + (t->x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    s->fret = t->fret;
    s->valid = 1u;
    t->ring_head = (t->ring_head + 1u) % NT_RING_SIZE;
}

static inline void nt_ring_fill(neck_tracker_t* t, int64_t now_ms) {
    int32_t xmm = (int32_t)(t->x_filt_mm + (t->x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    for (uint32_t i = 0u; i < NT_RING_SIZE; i++) {
        t->ring[i].t_ms = now_ms;
        t->ring[i].x_mm = xmm;
        t->ring[i].fret = t->fret;
        t->ring[i].valid = 1u;
    }
    t->ring_head = 0u;
}

/* Map |x_mm| to fret 0..AG_MAX_FRET so sliding either +X or -X from the
 * calibrated reference smoothly traverses frets regardless of 180 deg flip. */
static inline void nt_update_frets(neck_tracker_t* t) {
    float mm_f = t->mm_per_fret > 1.0f ? t->mm_per_fret : NT_DEFAULT_MM_PER_FRET;
    float raw_f = nt_clampf(nt_fabsf(t->x_raw_mm) / mm_f, 0.0f, (float)AG_MAX_FRET);
    int32_t rf = (int32_t)(raw_f + 0.5f);
    if (rf < 0) rf = 0;
    if (rf > (int32_t)AG_MAX_FRET) rf = (int32_t)AG_MAX_FRET;
    t->raw_fret = (uint8_t)rf;

    float fret_f = nt_clampf(nt_fabsf(t->x_filt_mm) / mm_f, 0.0f, (float)AG_MAX_FRET);
    uint8_t f = t->fret;
    while (f < AG_MAX_FRET && fret_f >= (float)f + NT_HYST_UP) {
        f++;
    }
    while (f > 0u && fret_f <= (float)(f - 1u) + NT_HYST_DOWN) {
        f--;
    }
    t->fret = f;
}

static inline void nt_init(neck_tracker_t* t, float mm_per_fret, float neck_sign) {
    for (uint32_t i = 0u; i < sizeof(*t); i++) ((uint8_t*)t)[i] = 0u;
    t->mm_per_fret = mm_per_fret > 1.0f ? mm_per_fret : NT_DEFAULT_MM_PER_FRET;
    t->neck_max_mm = t->mm_per_fret * (float)AG_MAX_FRET;
    t->neck_sign = neck_sign < 0.0f ? -1.0f : 1.0f;
    t->qw = 1.0f;
    t->g_ref = NT_GRAVITY_DEFAULT;
    t->az_meas = NT_GRAVITY_DEFAULT;
    nt_update_gravity_from_q(t);
}

static inline void nt_calibrate(neck_tracker_t* t, int64_t now_ms) {
    if (t->have_imu_sample) {
        float an = nt_sqrtf(t->ax_meas * t->ax_meas + t->ay_meas * t->ay_meas + t->az_meas * t->az_meas);
        if (an > 6.0f && an < 14.0f) {
            t->g_ref = an;
        } else {
            t->g_ref = NT_GRAVITY_DEFAULT;
        }
        nt_align_to_accel(t, t->ax_meas, t->ay_meas, t->az_meas);

        /* Capture gyro bias if currently nearly still */
        float gn = nt_sqrtf(t->gx_meas * t->gx_meas + t->gy_meas * t->gy_meas + t->gz_meas * t->gz_meas);
        if (gn < 0.35f) {
            t->bgx = t->gx_meas;
            t->bgy = t->gy_meas;
            t->bgz = t->gz_meas;
        }
        float res_x = t->ax_meas - t->gx_body;
        t->bax = nt_clampf(res_x, -0.5f, 0.5f);
    } else {
        t->g_ref = NT_GRAVITY_DEFAULT;
        t->bax = 0.0f;
    }

    t->cal_gx = t->gx_body;
    t->cal_gy = t->gy_body;
    t->cal_gz = t->gz_body;
    t->a_lin_x = 0.0f;
    t->prev_a_eff = 0.0f;
    t->vx_ms = 0.0f;
    t->x_raw_mm = 0.0f;
    t->x_filt_mm = 0.0f;
    t->euro_dx_hat = 0.0f;
    t->euro_init = 1u;
    t->stationary_ms = 0.0f;
    t->is_stationary = 1u;
    t->fret = 0u;
    t->raw_fret = 0u;
    t->calibrated = 1u;
    nt_ring_fill(t, now_ms);
}

static inline void nt_reset(neck_tracker_t* t, int64_t now_ms) {
    t->calibrated = 0u;
    t->vx_ms = 0.0f;
    t->prev_a_eff = 0.0f;
    t->x_raw_mm = 0.0f;
    t->x_filt_mm = 0.0f;
    t->euro_dx_hat = 0.0f;
    t->euro_init = 0u;
    t->fret = 0u;
    t->raw_fret = 0u;
    nt_ring_fill(t, now_ms);
}

/* Direct position set (used by HTTP /sim endpoint for E2E testing) */
static inline void nt_set_sim_position(neck_tracker_t* t, float x_mm, int64_t now_ms) {
    x_mm = nt_clampf(x_mm, -t->neck_max_mm, t->neck_max_mm);
    t->vx_ms = 0.0f;
    t->prev_a_eff = 0.0f;
    t->x_raw_mm = x_mm;
    t->x_filt_mm = x_mm;
    t->euro_dx_hat = 0.0f;
    t->euro_init = 1u;
    nt_update_frets(t);
    nt_ring_fill(t, now_ms);
}

/* Feed one 6-axis IMU sample (accel in m/s^2, gyro in rad/s, dt in seconds). */
static inline void nt_update_imu(neck_tracker_t* t,
                                 float ax, float ay, float az,
                                 float gx, float gy, float gz,
                                 float dt_s, int64_t now_ms) {
    if (dt_s < 0.002f) dt_s = 0.002f;
    if (dt_s > 0.060f) dt_s = 0.060f;

    t->ax_meas = ax;
    t->ay_meas = ay;
    t->az_meas = az;
    t->gx_meas = gx;
    t->gy_meas = gy;
    t->gz_meas = gz;
    t->imu_samples++;

    /* On very first real IMU sample, snap orientation directly to gravity */
    if (!t->have_imu_sample) {
        t->have_imu_sample = 1u;
        float an0 = nt_sqrtf(ax * ax + ay * ay + az * az);
        if (an0 > 6.0f && an0 < 14.0f) {
            t->g_ref = an0;
            nt_align_to_accel(t, ax, ay, az);
        }
    }

    float wx_raw = gx - t->bgx;
    float wy_raw = gy - t->bgy;
    float wz_raw = gz - t->bgz;
    float gyro_norm = nt_sqrtf(wx_raw * wx_raw + wy_raw * wy_raw + wz_raw * wz_raw);

    /* Pre-update linear accel estimate for translation-aware Mahony gating */
    float pre_lx = ax - t->gx_body;
    float pre_ly = ay - t->gy_body;
    float pre_lz = az - t->gz_body;
    float pre_lin_norm = nt_sqrtf(pre_lx * pre_lx + pre_ly * pre_ly + pre_lz * pre_lz);

    /* 1. Mahony quaternion update with translation-aware accel gating */
    float wx = wx_raw;
    float wy = wy_raw;
    float wz = wz_raw;

    float a_norm = nt_sqrtf(ax * ax + ay * ay + az * az);
    if (a_norm > 1.0f) {
        float dev = nt_fabsf(a_norm - t->g_ref);
        float w_a = 1.0f;
        /* Gate down when magnitude leaves 1g OR when translating without rotating */
        if (dev > 0.25f) {
            float w1 = 1.0f - (dev - 0.25f) * 0.80f;
            if (w1 < 0.02f) w1 = 0.02f;
            w_a = w1;
        }
        if (gyro_norm < 0.20f && pre_lin_norm > 0.30f) {
            float w2 = 1.0f - (pre_lin_norm - 0.30f) * 1.20f;
            if (w2 < 0.02f) w2 = 0.02f;
            if (w2 < w_a) w_a = w2;
        }

        float inv_a = 1.0f / a_norm;
        float ax_u = ax * inv_a;
        float ay_u = ay * inv_a;
        float az_u = az * inv_a;

        float qw = t->qw, qx = t->qx, qy = t->qy, qz = t->qz;
        float vx = 2.0f * (qx * qz - qw * qy);
        float vy = 2.0f * (qw * qx + qy * qz);
        float vz = qw * qw - qx * qx - qy * qy + qz * qz;

        float ex = (ay_u * vz - az_u * vy);
        float ey = (az_u * vx - ax_u * vz);
        float ez = (ax_u * vy - ay_u * vx);

        t->ex_int += NT_MAHONY_KI * w_a * ex * dt_s;
        t->ey_int += NT_MAHONY_KI * w_a * ey * dt_s;
        t->ez_int += NT_MAHONY_KI * w_a * ez * dt_s;
        t->ex_int = nt_clampf(t->ex_int, -0.25f, 0.25f);
        t->ey_int = nt_clampf(t->ey_int, -0.25f, 0.25f);
        t->ez_int = nt_clampf(t->ez_int, -0.25f, 0.25f);

        wx += NT_MAHONY_KP * w_a * ex + t->ex_int;
        wy += NT_MAHONY_KP * w_a * ey + t->ey_int;
        wz += NT_MAHONY_KP * w_a * ez + t->ez_int;
    }

    float qw = t->qw, qx = t->qx, qy = t->qy, qz = t->qz;
    float half_dt = 0.5f * dt_s;
    t->qw = qw + (-qx * wx - qy * wy - qz * wz) * half_dt;
    t->qx = qx + ( qw * wx + qy * wz - qz * wy) * half_dt;
    t->qy = qy + ( qw * wy - qx * wz + qz * wx) * half_dt;
    t->qz = qz + ( qw * wz + qx * wy - qy * wx) * half_dt;
    nt_normalize_q(t);

    /* 2. Gravity subtraction in device body frame */
    float a_lin_x = (ax - t->gx_body) - t->bax;
    float a_lin_y = (ay - t->gy_body);
    float a_lin_z = (az - t->gz_body);
    t->a_lin_x = a_lin_x;

    /* 3. Stationary detection (tracked even before calibration for live status + bias) */
    float alin_norm = nt_sqrtf(a_lin_x * a_lin_x + a_lin_y * a_lin_y + a_lin_z * a_lin_z);
    if (gyro_norm < NT_ZUPT_GYRO_RADS &&
        nt_fabsf(a_lin_x) < NT_ZUPT_ALIN_X_MS2 &&
        alin_norm < NT_ZUPT_ALIN_NORM_MS2) {
        t->stationary_ms += dt_s * 1000.0f;
        if (t->stationary_ms > 5000.0f) t->stationary_ms = 5000.0f;
    } else {
        t->stationary_ms = 0.0f;
    }
    t->is_stationary = (t->stationary_ms >= NT_ZUPT_HOLD_MS) ? 1u : 0u;

    if (t->is_stationary) {
        /* Very slow stationary bias tracking for rock-solid zero */
        float res_x = ax - t->gx_body;
        t->bax = nt_clampf(t->bax + 0.015f * (res_x - t->bax), -0.5f, 0.5f);
        t->bgx += 0.005f * (gx - t->bgx);
        t->bgy += 0.005f * (gy - t->bgy);
        t->bgz += 0.005f * (gz - t->bgz);
    }

    if (!t->calibrated) {
        return;
    }

    /* 4. Deadzoned local-X acceleration -> velocity -> signed displacement (mm) */
    float a_neck = t->neck_sign * a_lin_x;
    float a_eff = 0.0f;
    if (a_neck > NT_ACCEL_DEADZONE_MS2) {
        a_eff = a_neck - NT_ACCEL_DEADZONE_MS2;
    } else if (a_neck < -NT_ACCEL_DEADZONE_MS2) {
        a_eff = a_neck + NT_ACCEL_DEADZONE_MS2;
    }

    float vx_old = t->vx_ms;
    float vx_new = vx_old + 0.5f * (t->prev_a_eff + a_eff) * dt_s;
    t->prev_a_eff = a_eff;

    if (t->is_stationary) {
        if (t->stationary_ms >= NT_ZUPT_ZERO_MS) {
            vx_new = 0.0f;
            t->prev_a_eff = 0.0f;
        } else {
            vx_new *= 0.45f;
            if (nt_fabsf(vx_new) < 0.005f) vx_new = 0.0f;
        }
    } else {
        vx_new /= (1.0f + NT_VEL_DAMP_RATE * dt_s);
    }

    vx_new = nt_clampf(vx_new, -NT_MAX_VEL_MS, NT_MAX_VEL_MS);
    float dx_mm = 0.5f * (vx_old + vx_new) * dt_s * 1000.0f;
    t->vx_ms = vx_new;
    t->x_raw_mm += dx_mm;

    /* Bi-directional rail clamping [-neck_max_mm, +neck_max_mm] with anti-windup */
    if (t->x_raw_mm <= -t->neck_max_mm) {
        t->x_raw_mm = -t->neck_max_mm;
        if (t->vx_ms < 0.0f) t->vx_ms = 0.0f;
    } else if (t->x_raw_mm >= t->neck_max_mm) {
        t->x_raw_mm = t->neck_max_mm;
        if (t->vx_ms > 0.0f) t->vx_ms = 0.0f;
    }

    /* 5. 1-Euro low-pass filter on x_raw_mm */
    if (!t->euro_init) {
        t->x_filt_mm = t->x_raw_mm;
        t->euro_dx_hat = 0.0f;
        t->euro_init = 1u;
    } else {
        float dx = (t->x_raw_mm - t->x_filt_mm) / dt_s;
        float a_d = nt_euro_alpha(NT_EURO_D_CUTOFF_HZ, dt_s);
        t->euro_dx_hat = a_d * dx + (1.0f - a_d) * t->euro_dx_hat;
        float cutoff = NT_EURO_MIN_CUTOFF_HZ + NT_EURO_BETA * nt_fabsf(t->euro_dx_hat);
        float a_x = nt_euro_alpha(cutoff, dt_s);
        t->x_filt_mm = a_x * t->x_raw_mm + (1.0f - a_x) * t->x_filt_mm;
    }

    /* 6. Schmitt-trigger fret quantization + lookback history */
    nt_update_frets(t);
    nt_ring_push(t, now_ms);
}

/* Look up fret and x_mm from ~lookback_ms ago to guard against strum impact jerk. */
static inline void nt_latch_strum(const neck_tracker_t* t, int64_t now_ms, int64_t lookback_ms,
                                  uint8_t* out_fret, int32_t* out_x_mm) {
    int64_t target = now_ms - lookback_ms;
    int64_t best_err = 1000000;
    const nt_hist_sample_t* best = 0;

    for (uint32_t i = 0u; i < NT_RING_SIZE; i++) {
        const nt_hist_sample_t* s = &t->ring[i];
        if (!s->valid) continue;
        int64_t age = now_ms - s->t_ms;
        if (age < 0 || age > 150) continue;
        int64_t err = s->t_ms - target;
        if (err < 0) err = -err;
        if (err < best_err) {
            best_err = err;
            best = s;
        }
    }

    if (best) {
        *out_fret = best->fret;
        *out_x_mm = best->x_mm;
    } else {
        *out_fret = t->fret;
        *out_x_mm = (int32_t)(t->x_filt_mm + (t->x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    }
}

#endif /* AIRGUITAR_NECK_TRACKER_H */
