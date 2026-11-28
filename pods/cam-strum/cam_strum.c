/*
 * airguitar-cam-strum: Camera-based YOLO fist-movement strumming Wasm pod
 * for the kube32 air guitar cluster (geektar).
 *
 * Receives real-time fist detections ({cx, cy, w, h, conf, t_ms}) via HTTP
 * POST /detect from the Mac YOLO fist tracker (ml/fist-yolo/detector.py),
 * smooths vertical hand trajectory with a 1-Euro filter, computes vertical
 * velocity vy (screen heights / sec), and detects crisp down-strum / up-strum
 * crossings of a configurable strum zone with velocity gating, debounce, and
 * re-arm hysteresis.
 *
 * When a strum triggers, emits a standard airguitar.strum event over kube32
 * CHANNEL_IPC using pods/common/airguitar_proto.h (seq offset >= 100000 so it
 * never collides with AtomS3 Lite's airguitar-strum seq in airguitar-synth's
 * dedup ring).
 *
 * Also supports GET /frame.jpg via k32_camera_capture_jpeg() when deployed on
 * ESP-Mosaico with hardware.kube32.io/camera; on macOS (mac-audio), returns
 * HTTP 503 with the Mosaico camera proxy hint.
 *
 * HTTP API (port 7000 / Mac pod port 17001):
 *   GET  / or /status       JSON kinematics state, counters, config, camera info
 *   POST /detect            Ingest fist bbox {cx,cy,w,h,conf,t_ms,present}
 *   POST /config            Update zone_y, hyst_y, min_vy, debounce_ms, etc.
 *   POST /reset             Reset 1-Euro filter & re-arm (optional emit_ctrl=1)
 *   POST /strum             Emit a direct test airguitar.strum event
 *   GET  /frame.jpg         Capture hardware JPEG if local camera is granted
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

#define TWO_PI_F               6.2831853f
#define CAM_JPEG_CAP           (128u * 1024u)
#define DEFAULT_SEQ_BASE       100000u

/* Default kinematics parameters (normalized image coords 0..1, Y downward) */
#define DEF_ZONE_Y             0.55f
#define DEF_HYST_Y             0.07f
#define DEF_MIN_VY             0.75f   /* screen heights / sec */
#define DEF_MIN_CONF           0.35f
#define DEF_DEBOUNCE_MS        130u
#define DEF_TRACK_TIMEOUT_MS   450u
#define DEF_UP_STRUM           1u
#define DEF_MIN_CUTOFF         1.80f   /* Hz */
#define DEF_BETA               0.45f   /* speed coefficient */
#define DEF_D_CUTOFF           2.50f   /* Hz */
#define DEF_ZONE_X_MIN         0.00f
#define DEF_ZONE_X_MAX         1.00f
#define DEF_LOG_EVERY          15u

#define STRUM_DIR_NONE         0u
#define STRUM_DIR_DOWN         1u
#define STRUM_DIR_UP           2u

/* ---- Linear memory buffers (fits comfortably in 256 KiB) ------------- */
static uint8_t  g_req_buf[2048];
static char     g_resp_buf[1536];
static char     g_ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
static char     g_log_buf[384];
static uint8_t  g_jpeg_buf[CAM_JPEG_CAP];

/* ---- Configuration --------------------------------------------------- */
static float    cfg_zone_y = DEF_ZONE_Y;
static float    cfg_hyst_y = DEF_HYST_Y;
static float    cfg_min_vy = DEF_MIN_VY;
static float    cfg_min_conf = DEF_MIN_CONF;
static float    cfg_min_cutoff = DEF_MIN_CUTOFF;
static float    cfg_beta = DEF_BETA;
static float    cfg_d_cutoff = DEF_D_CUTOFF;
static float    cfg_zone_x_min = DEF_ZONE_X_MIN;
static float    cfg_zone_x_max = DEF_ZONE_X_MAX;
static uint32_t cfg_debounce_ms = DEF_DEBOUNCE_MS;
static uint32_t cfg_track_timeout_ms = DEF_TRACK_TIMEOUT_MS;
static uint8_t  cfg_up_strum = DEF_UP_STRUM;
static uint32_t cfg_log_every = DEF_LOG_EVERY;

/* ---- 1-Euro Filter state --------------------------------------------- */
typedef struct {
    uint8_t initialized;
    float   x_hat;
    float   dx_hat;
} one_euro_t;

static one_euro_t g_filt_x;
static one_euro_t g_filt_y;

/* ---- Tracker & strum state machine ----------------------------------- */
static uint8_t  g_tracked = 0u;
static uint8_t  g_armed_down = 1u;
static uint8_t  g_armed_up = 0u;

static float    g_raw_cx = 0.0f;
static float    g_raw_cy = 0.0f;
static float    g_raw_w = 0.0f;
static float    g_raw_h = 0.0f;
static float    g_raw_conf = 0.0f;
static float    g_filt_cx = 0.0f;
static float    g_filt_cy = 0.0f;
static float    g_vy = 0.0f;
static int64_t  g_last_det_t_ms = 0;      /* detection timestamp (client or node) */
static int64_t  g_last_det_node_ms = 0;   /* local node k32_time_ms() */

/* ---- Counters & telemetry -------------------------------------------- */
static uint32_t g_seq = DEFAULT_SEQ_BASE;
static uint32_t g_detect_count = 0u;
static uint32_t g_valid_detect_count = 0u;
static uint32_t g_strum_count = 0u;
static uint32_t g_down_count = 0u;
static uint32_t g_up_count = 0u;
static uint32_t g_last_strum_seq = 0u;
static uint8_t  g_last_strum_dir = STRUM_DIR_NONE;
static float    g_last_strum_vy = 0.0f;
static int64_t  g_last_strum_t_ms = -100000;
static int32_t  g_last_emit_rc = 0;

/* ---- Optional local camera probe ------------------------------------- */
static int32_t  g_cam_rc = K32_ERR_NODEV;
static uint32_t g_cam_w = 0u;
static uint32_t g_cam_h = 0u;
static int32_t  g_last_jpeg_sz = 0;

/* ---- Freestanding math & string helpers ------------------------------ */

static inline float fabsf_local(float x) {
    return x < 0.0f ? -x : x;
}

static inline float clampf_local(float x, float lo, float hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static NOINLINE uint32_t str_len(const char* s) {
    uint32_t n = 0u;
    while (s[n] != '\0') n++;
    return n;
}

static NOINLINE int mem_eq(const char* a, uint32_t alen, const char* b) {
    uint32_t i = 0u;
    while (i < alen && b[i] != '\0') {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return (i == alen && b[i] == '\0') ? 1 : 0;
}

/* Format fixed-point float with 3 decimal places (e.g. -1.234) */
static NOINLINE void w_f3(ag_writer_t* w, float v) {
    if (v != v) { /* NaN guard */
        ag_w_str(w, "0.000");
        return;
    }
    if (v < 0.0f) {
        ag_w_ch(w, '-');
        v = -v;
    }
    if (v > 999999.0f) v = 999999.0f;
    uint64_t scaled = (uint64_t)(v * 1000.0f + 0.5f);
    uint64_t whole = scaled / 1000u;
    uint32_t frac = (uint32_t)(scaled % 1000u);
    ag_w_u64(w, whole);
    ag_w_ch(w, '.');
    ag_w_ch(w, (char)('0' + (frac / 100u) % 10u));
    ag_w_ch(w, (char)('0' + (frac / 10u) % 10u));
    ag_w_ch(w, (char)('0' + (frac % 10u)));
}

static NOINLINE void w_f2(ag_writer_t* w, float v) {
    if (v != v) {
        ag_w_str(w, "0.00");
        return;
    }
    if (v < 0.0f) {
        ag_w_ch(w, '-');
        v = -v;
    }
    if (v > 999999.0f) v = 999999.0f;
    uint64_t scaled = (uint64_t)(v * 100.0f + 0.5f);
    uint64_t whole = scaled / 100u;
    uint32_t frac = (uint32_t)(scaled % 100u);
    ag_w_u64(w, whole);
    ag_w_ch(w, '.');
    ag_w_ch(w, (char)('0' + (frac / 10u) % 10u));
    ag_w_ch(w, (char)('0' + (frac % 10u)));
}

static NOINLINE int parse_float_slice(const char* s, uint32_t len, float* out) {
    if (!s || len == 0u || !out) return 0;
    uint32_t i = 0u;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i >= len) return 0;

    int neg = 0;
    if (s[i] == '-') {
        neg = 1;
        i++;
    } else if (s[i] == '+') {
        i++;
    }

    int any = 0;
    double val = 0.0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        val = val * 10.0 + (double)(s[i] - '0');
        any = 1;
        i++;
    }
    if (i < len && s[i] == '.') {
        i++;
        double scale = 0.1;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            val += (double)(s[i] - '0') * scale;
            scale *= 0.1;
            any = 1;
            i++;
        }
    }
    if (!any) return 0;
    *out = (float)(neg ? -val : val);
    return 1;
}

static NOINLINE int parse_i64_slice(const char* s, uint32_t len, int64_t* out) {
    if (!s || len == 0u || !out) return 0;
    uint32_t i = 0u;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i >= len) return 0;

    int neg = 0;
    if (s[i] == '-') {
        neg = 1;
        i++;
    } else if (s[i] == '+') {
        i++;
    }
    if (i >= len || s[i] < '0' || s[i] > '9') return 0;

    uint64_t acc = 0u;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        acc = acc * 10u + (uint64_t)(s[i] - '0');
        i++;
    }
    *out = neg ? -(int64_t)acc : (int64_t)acc;
    return 1;
}

static NOINLINE int json_get_float(const char* data, uint32_t len, const char* key, float* out) {
    if (!data || !key || !out) return 0;
    uint32_t klen = str_len(key);
    if (klen == 0u || len < klen + 3u) return 0;

    for (uint32_t i = 0u; i + klen + 2u < len; i++) {
        if (data[i] != '"') continue;
        uint32_t j = 0u;
        while (j < klen && data[i + 1u + j] == key[j]) j++;
        if (j != klen || data[i + 1u + klen] != '"') continue;

        uint32_t p = i + 2u + klen;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len || data[p] != ':') continue;
        p++;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len) return 0;

        uint32_t start = p;
        while (p < len && ((data[p] >= '0' && data[p] <= '9') || data[p] == '-' || data[p] == '+' || data[p] == '.')) {
            p++;
        }
        return parse_float_slice(data + start, p - start, out);
    }
    return 0;
}

static NOINLINE int query_get_slice(const char* q, uint32_t qlen, const char* key,
                                    const char** out_ptr, uint32_t* out_len) {
    if (!q || qlen == 0u || !key) return 0;
    uint32_t klen = str_len(key);
    for (uint32_t i = 0u; i + klen < qlen; i++) {
        if ((i != 0u && q[i - 1u] != '&') || q[i + klen] != '=') continue;
        uint32_t j = 0u;
        while (j < klen && q[i + j] == key[j]) j++;
        if (j != klen) continue;
        uint32_t start = i + klen + 1u;
        uint32_t end = start;
        while (end < qlen && q[end] != '&') end++;
        *out_ptr = q + start;
        *out_len = end - start;
        return 1;
    }
    return 0;
}

static NOINLINE int param_get_float(const char* body, uint32_t blen,
                                    const char* query, uint32_t qlen,
                                    const char* key, float* out) {
    if (blen > 0u && json_get_float(body, blen, key, out)) return 1;
    const char* s = 0;
    uint32_t sl = 0u;
    if (query_get_slice(query, qlen, key, &s, &sl)) {
        return parse_float_slice(s, sl, out);
    }
    return 0;
}

static NOINLINE int param_get_i64(const char* body, uint32_t blen,
                                  const char* query, uint32_t qlen,
                                  const char* key, int64_t* out) {
    if (blen > 0u && ag_json_get_i64(body, blen, key, out)) return 1;
    const char* s = 0;
    uint32_t sl = 0u;
    if (query_get_slice(query, qlen, key, &s, &sl)) {
        return parse_i64_slice(s, sl, out);
    }
    return 0;
}

static NOINLINE uint32_t env_u32(const char* key, uint32_t def) {
    char tmp[24];
    int32_t n = k32_env_get(key, str_len(key), tmp, sizeof(tmp));
    if (n <= 0) return def;
    int64_t v = 0;
    if (!parse_i64_slice(tmp, (uint32_t)n, &v) || v < 0) return def;
    return (uint32_t)v;
}

static NOINLINE float env_float(const char* key, float def) {
    char tmp[24];
    int32_t n = k32_env_get(key, str_len(key), tmp, sizeof(tmp));
    if (n <= 0) return def;
    float v = def;
    return parse_float_slice(tmp, (uint32_t)n, &v) ? v : def;
}

static NOINLINE const char* dir_name(uint8_t dir) {
    if (dir == STRUM_DIR_DOWN) return "down";
    if (dir == STRUM_DIR_UP) return "up";
    return "none";
}

/* ---- 1-Euro Filter (Casiez et al., CHI 2012) ------------------------- */

static inline float smoothing_alpha(float cutoff_hz, float dt_s) {
    if (cutoff_hz <= 0.001f) cutoff_hz = 0.001f;
    float tau = 1.0f / (TWO_PI_F * cutoff_hz);
    return dt_s / (dt_s + tau);
}

static NOINLINE void one_euro_reset(one_euro_t* f) {
    f->initialized = 0u;
    f->x_hat = 0.0f;
    f->dx_hat = 0.0f;
}

static NOINLINE float one_euro_update(one_euro_t* f, float x, float dt_s,
                                      float min_cutoff, float beta, float d_cutoff,
                                      float* out_dx) {
    if (!f->initialized) {
        f->initialized = 1u;
        f->x_hat = x;
        f->dx_hat = 0.0f;
        if (out_dx) *out_dx = 0.0f;
        return x;
    }
    float dx = (x - f->x_hat) / dt_s;
    float a_d = smoothing_alpha(d_cutoff, dt_s);
    float dx_hat = a_d * dx + (1.0f - a_d) * f->dx_hat;
    float cutoff = min_cutoff + beta * fabsf_local(dx_hat);
    float a = smoothing_alpha(cutoff, dt_s);
    float x_hat = a * x + (1.0f - a) * f->x_hat;

    f->x_hat = x_hat;
    f->dx_hat = dx_hat;
    if (out_dx) *out_dx = dx_hat;
    return x_hat;
}

/* ---- Strum event emission & structured logging ----------------------- */

static NOINLINE int32_t emit_cam_strum(uint8_t dir, float vy, int64_t det_t_ms,
                                       int64_t node_ms, const char* src) {
    ag_strum_msg_t msg;
    msg.seq = ++g_seq;
    msg.t_atom_ms = node_ms;

    /* Map strum speed |vy| to a compact gesture duration (20..120 ms) */
    float speed = fabsf_local(vy);
    uint32_t dur_ms = 40u;
    if (speed > 0.1f) {
        float est = 80.0f / speed;
        if (est < 18.0f) est = 18.0f;
        if (est > 120.0f) est = 120.0f;
        dur_ms = (uint32_t)(est + 0.5f);
    }
    msg.press_ms = dur_ms;

    uint32_t n = ag_encode_strum(g_ev_buf, sizeof(g_ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_STRUM, AG_TOPIC_STRUM_LEN, g_ev_buf, n)
                          : K32_ERR_TOOBIG;

    g_last_emit_rc = rc;
    g_last_strum_seq = msg.seq;
    g_last_strum_dir = dir;
    g_last_strum_vy = vy;
    g_last_strum_t_ms = det_t_ms;
    g_strum_count++;
    if (dir == STRUM_DIR_DOWN) g_down_count++;
    else if (dir == STRUM_DIR_UP) g_up_count++;

    ag_writer_t lg;
    ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
    ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, node_ms);
    ag_w_str(&lg, " ev=strum dir="); ag_w_str(&lg, dir_name(dir));
    ag_w_str(&lg, " seq="); ag_w_u64(&lg, msg.seq);
    ag_w_str(&lg, " src="); ag_w_str(&lg, src);
    ag_w_str(&lg, " bbox=["); w_f3(&lg, g_raw_cx); ag_w_ch(&lg, ',');
    w_f3(&lg, g_raw_cy); ag_w_ch(&lg, ',');
    w_f3(&lg, g_raw_w); ag_w_ch(&lg, ',');
    w_f3(&lg, g_raw_h); ag_w_ch(&lg, ']');
    ag_w_str(&lg, " conf="); w_f2(&lg, g_raw_conf);
    ag_w_str(&lg, " cy_f="); w_f3(&lg, g_filt_cy);
    ag_w_str(&lg, " vy="); w_f3(&lg, vy);
    ag_w_str(&lg, " emit_rc="); ag_w_i64(&lg, rc);
    k32_log(g_log_buf, lg.len);

    return rc;
}

static NOINLINE void reset_tracker(void) {
    one_euro_reset(&g_filt_x);
    one_euro_reset(&g_filt_y);
    g_tracked = 0u;
    g_armed_down = 1u;
    g_armed_up = 0u;
    g_vy = 0.0f;
    g_last_strum_t_ms = -100000;
}

/* ---- Core fist kinematics update ------------------------------------- */

typedef struct {
    uint8_t  tracked;
    uint8_t  strum_fired;
    uint8_t  strum_dir;
    uint32_t strum_seq;
    int32_t  emit_rc;
    float    cy_filt;
    float    vy;
} detect_result_t;

static NOINLINE detect_result_t process_detection(float cx, float cy, float w, float h,
                                                  float conf, int64_t det_t_ms,
                                                  int present, int64_t node_ms) {
    detect_result_t res;
    res.tracked = 0u;
    res.strum_fired = 0u;
    res.strum_dir = STRUM_DIR_NONE;
    res.strum_seq = 0u;
    res.emit_rc = 0;
    res.cy_filt = g_filt_cy;
    res.vy = 0.0f;

    g_detect_count++;

    if (!present || conf < cfg_min_conf) {
        if (g_tracked && (det_t_ms - g_last_det_t_ms) > (int64_t)cfg_track_timeout_ms) {
            reset_tracker();
        }
        return res;
    }

    /* Clamp normalized coordinates */
    cx = clampf_local(cx, 0.0f, 1.0f);
    cy = clampf_local(cy, 0.0f, 1.0f);
    w  = clampf_local(w,  0.0f, 1.0f);
    h  = clampf_local(h,  0.0f, 1.0f);
    conf = clampf_local(conf, 0.0f, 1.0f);

    /* Horizontal ROI gate */
    if (cx < cfg_zone_x_min || cx > cfg_zone_x_max) {
        return res;
    }

    /* Reset filter after long tracking gap so re-entry never causes a velocity spike */
    int64_t dt_ms = g_tracked ? (det_t_ms - g_last_det_t_ms) : 0;
    if (!g_tracked || dt_ms <= 0 || dt_ms > (int64_t)cfg_track_timeout_ms) {
        one_euro_reset(&g_filt_x);
        one_euro_reset(&g_filt_y);
        g_tracked = 0u;
    }

    float dt_s = (dt_ms > 0) ? ((float)dt_ms * 0.001f) : (1.0f / 30.0f);
    dt_s = clampf_local(dt_s, 0.005f, 0.250f);

    float prev_cy = g_filt_cy;
    uint8_t was_tracked = g_tracked;

    float vx_unused = 0.0f;
    float vy_filt = 0.0f;
    float fx = one_euro_update(&g_filt_x, cx, dt_s, cfg_min_cutoff, cfg_beta, cfg_d_cutoff, &vx_unused);
    float fy = one_euro_update(&g_filt_y, cy, dt_s, cfg_min_cutoff, cfg_beta, cfg_d_cutoff, &vy_filt);

    /* Also compute instantaneous raw step velocity to catch fast single-frame jumps */
    float vy_inst = was_tracked ? ((cy - g_raw_cy) / dt_s) : 0.0f;
    float vy_eff = vy_filt;
    if (was_tracked && fabsf_local(vy_inst) > fabsf_local(vy_filt) &&
        ((vy_inst > 0.0f && vy_filt >= 0.0f) || (vy_inst < 0.0f && vy_filt <= 0.0f))) {
        /* Blend 50/50 when instantaneous burst agrees in direction with filtered vy */
        vy_eff = 0.5f * vy_filt + 0.5f * vy_inst;
    }

    float prev_raw_cy = g_raw_cy;

    g_raw_cx = cx;
    g_raw_cy = cy;
    g_raw_w = w;
    g_raw_h = h;
    g_raw_conf = conf;
    g_filt_cx = fx;
    g_filt_cy = fy;
    g_vy = vy_eff;
    g_last_det_t_ms = det_t_ms;
    g_last_det_node_ms = node_ms;
    g_tracked = 1u;
    g_valid_detect_count++;

    float upper_arm = cfg_zone_y - cfg_hyst_y;
    float lower_arm = cfg_zone_y + cfg_hyst_y;

    if (!was_tracked) {
        /* Initial entry sets arming cleanly based on which side of the strum line we entered */
        g_armed_down = (fy < cfg_zone_y) ? 1u : 0u;
        g_armed_up   = (fy > cfg_zone_y) ? 1u : 0u;
    } else {
        /* Re-arm hysteresis thresholds */
        if (fy <= upper_arm) g_armed_down = 1u;
        if (fy >= lower_arm) g_armed_up = 1u;

        int64_t since_strum = det_t_ms - g_last_strum_t_ms;
        int debounced_ok = (det_t_ms < g_last_strum_t_ms || since_strum >= (int64_t)cfg_debounce_ms) ? 1 : 0;

        /* Detect downward crossing across zone_y */
        int crossed_down = ((prev_cy < cfg_zone_y && fy >= cfg_zone_y) ||
                            (prev_raw_cy < cfg_zone_y && cy >= cfg_zone_y));
        int crossed_up   = ((prev_cy > cfg_zone_y && fy <= cfg_zone_y) ||
                            (prev_raw_cy > cfg_zone_y && cy <= cfg_zone_y));

        if (debounced_ok && g_armed_down && crossed_down && vy_eff >= cfg_min_vy) {
            g_armed_down = 0u;
            g_armed_up = 1u;
            res.emit_rc = emit_cam_strum(STRUM_DIR_DOWN, vy_eff, det_t_ms, node_ms, "yolo");
            res.strum_fired = 1u;
            res.strum_dir = STRUM_DIR_DOWN;
            res.strum_seq = g_last_strum_seq;
        } else if (debounced_ok && cfg_up_strum && g_armed_up && crossed_up && vy_eff <= -cfg_min_vy) {
            g_armed_up = 0u;
            g_armed_down = 1u;
            res.emit_rc = emit_cam_strum(STRUM_DIR_UP, vy_eff, det_t_ms, node_ms, "yolo");
            res.strum_fired = 1u;
            res.strum_dir = STRUM_DIR_UP;
            res.strum_seq = g_last_strum_seq;
        }
    }

    if (!res.strum_fired && cfg_log_every > 0u && (g_valid_detect_count % cfg_log_every) == 0u) {
        ag_writer_t lg;
        ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
        ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, node_ms);
        ag_w_str(&lg, " ev=detect n="); ag_w_u64(&lg, g_valid_detect_count);
        ag_w_str(&lg, " bbox=["); w_f3(&lg, cx); ag_w_ch(&lg, ',');
        w_f3(&lg, cy); ag_w_ch(&lg, ',');
        w_f3(&lg, w); ag_w_ch(&lg, ',');
        w_f3(&lg, h); ag_w_ch(&lg, ']');
        ag_w_str(&lg, " conf="); w_f2(&lg, conf);
        ag_w_str(&lg, " cy_f="); w_f3(&lg, fy);
        ag_w_str(&lg, " vy="); w_f3(&lg, vy_eff);
        ag_w_str(&lg, " armed=");
        ag_w_ch(&lg, g_armed_down ? 'D' : '-');
        ag_w_ch(&lg, g_armed_up ? 'U' : '-');
        k32_log(g_log_buf, lg.len);
    }

    res.tracked = 1u;
    res.cy_filt = fy;
    res.vy = vy_eff;
    return res;
}

/* ---- Pod lifecycle exports ------------------------------------------- */

K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(g_req_buf) ? (uint32_t)(uintptr_t)g_req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    g_seq = env_u32("SEQ_BASE", DEFAULT_SEQ_BASE);
    cfg_zone_y = clampf_local(env_float("ZONE_Y", DEF_ZONE_Y), 0.10f, 0.90f);
    cfg_hyst_y = clampf_local(env_float("HYST_Y", DEF_HYST_Y), 0.01f, 0.30f);
    cfg_min_vy = clampf_local(env_float("MIN_VY", DEF_MIN_VY), 0.05f, 10.0f);
    cfg_min_conf = clampf_local(env_float("MIN_CONF", DEF_MIN_CONF), 0.05f, 0.99f);
    cfg_debounce_ms = env_u32("DEBOUNCE_MS", DEF_DEBOUNCE_MS);
    cfg_up_strum = (uint8_t)(env_u32("UP_STRUM", DEF_UP_STRUM) ? 1u : 0u);
    cfg_log_every = env_u32("LOG_EVERY", DEF_LOG_EVERY);

    reset_tracker();

    /* Probe local camera (succeeds on ESP-Mosaico when granted CAMERA, returns
     * K32_ERR_PERM / K32_ERR_NODEV cleanly on macOS). */
    k32_camera_info_t ci;
    ci.width = 0u;
    ci.height = 0u;
    ci.pixel_format = 0u;
    ci.flags = 0u;
    g_cam_rc = k32_camera_info(&ci);
    if (g_cam_rc == 0) {
        g_cam_w = ci.width;
        g_cam_h = ci.height;
    }

    int64_t now_ms = k32_time_ms();
    ag_writer_t lg;
    ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
    ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, now_ms);
    ag_w_str(&lg, " ev=init seq_base="); ag_w_u64(&lg, g_seq);
    ag_w_str(&lg, " zone_y="); w_f2(&lg, cfg_zone_y);
    ag_w_str(&lg, " hyst_y="); w_f2(&lg, cfg_hyst_y);
    ag_w_str(&lg, " min_vy="); w_f2(&lg, cfg_min_vy);
    ag_w_str(&lg, " debounce_ms="); ag_w_u64(&lg, cfg_debounce_ms);
    ag_w_str(&lg, " up_strum="); ag_w_u64(&lg, cfg_up_strum);
    ag_w_str(&lg, " cam_rc="); ag_w_i64(&lg, g_cam_rc);
    k32_log(g_log_buf, lg.len);
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    if (g_tracked && (now_ms - g_last_det_node_ms) > (int64_t)cfg_track_timeout_ms) {
        reset_tracker();
    }
    return 0;
}

/* ---- JSON builders --------------------------------------------------- */

static NOINLINE void write_config_json(ag_writer_t* w) {
    ag_w_str(w, "{\"zone_y\":"); w_f3(w, cfg_zone_y);
    ag_w_str(w, ",\"hyst_y\":"); w_f3(w, cfg_hyst_y);
    ag_w_str(w, ",\"min_vy\":"); w_f3(w, cfg_min_vy);
    ag_w_str(w, ",\"min_conf\":"); w_f3(w, cfg_min_conf);
    ag_w_str(w, ",\"debounce_ms\":"); ag_w_u64(w, cfg_debounce_ms);
    ag_w_str(w, ",\"track_timeout_ms\":"); ag_w_u64(w, cfg_track_timeout_ms);
    ag_w_str(w, ",\"up_strum\":"); ag_w_u64(w, cfg_up_strum);
    ag_w_str(w, ",\"min_cutoff\":"); w_f3(w, cfg_min_cutoff);
    ag_w_str(w, ",\"beta\":"); w_f3(w, cfg_beta);
    ag_w_str(w, ",\"d_cutoff\":"); w_f3(w, cfg_d_cutoff);
    ag_w_str(w, ",\"zone_x_min\":"); w_f3(w, cfg_zone_x_min);
    ag_w_str(w, ",\"zone_x_max\":"); w_f3(w, cfg_zone_x_max);
    ag_w_str(w, ",\"log_every\":"); ag_w_u64(w, cfg_log_every);
    ag_w_ch(w, '}');
}

static NOINLINE void write_status_json(ag_writer_t* w, int64_t now_ms) {
    ag_w_str(w, "{\"ok\":true,\"pod\":\"airguitar-cam-strum\"");
    ag_w_str(w, ",\"t_ms\":"); ag_w_i64(w, now_ms);
    ag_w_str(w, ",\"tracked\":"); ag_w_str(w, g_tracked ? "true" : "false");
    ag_w_str(w, ",\"armed_down\":"); ag_w_str(w, g_armed_down ? "true" : "false");
    ag_w_str(w, ",\"armed_up\":"); ag_w_str(w, g_armed_up ? "true" : "false");
    ag_w_str(w, ",\"seq\":"); ag_w_u64(w, g_seq);
    ag_w_str(w, ",\"detections\":"); ag_w_u64(w, g_detect_count);
    ag_w_str(w, ",\"valid_detections\":"); ag_w_u64(w, g_valid_detect_count);
    ag_w_str(w, ",\"strums\":"); ag_w_u64(w, g_strum_count);
    ag_w_str(w, ",\"down_strums\":"); ag_w_u64(w, g_down_count);
    ag_w_str(w, ",\"up_strums\":"); ag_w_u64(w, g_up_count);
    ag_w_str(w, ",\"last_strum\":{\"seq\":"); ag_w_u64(w, g_last_strum_seq);
    ag_w_str(w, ",\"dir\":\""); ag_w_str(w, dir_name(g_last_strum_dir));
    ag_w_str(w, "\",\"vy\":"); w_f3(w, g_last_strum_vy);
    ag_w_str(w, ",\"t_ms\":"); ag_w_i64(w, g_last_strum_t_ms);
    ag_w_str(w, ",\"emit_rc\":"); ag_w_i64(w, g_last_emit_rc);
    ag_w_str(w, "},\"fist\":{\"cx\":"); w_f3(w, g_raw_cx);
    ag_w_str(w, ",\"cy\":"); w_f3(w, g_raw_cy);
    ag_w_str(w, ",\"w\":"); w_f3(w, g_raw_w);
    ag_w_str(w, ",\"h\":"); w_f3(w, g_raw_h);
    ag_w_str(w, ",\"conf\":"); w_f3(w, g_raw_conf);
    ag_w_str(w, ",\"cx_filt\":"); w_f3(w, g_filt_cx);
    ag_w_str(w, ",\"cy_filt\":"); w_f3(w, g_filt_cy);
    ag_w_str(w, ",\"vy\":"); w_f3(w, g_vy);
    ag_w_str(w, "},\"camera\":{\"local_ok\":"); ag_w_str(w, g_cam_rc == 0 ? "true" : "false");
    ag_w_str(w, ",\"rc\":"); ag_w_i64(w, g_cam_rc);
    ag_w_str(w, ",\"w\":"); ag_w_u64(w, g_cam_w);
    ag_w_str(w, ",\"h\":"); ag_w_u64(w, g_cam_h);
    ag_w_str(w, ",\"last_jpeg_bytes\":"); ag_w_i64(w, g_last_jpeg_sz);
    ag_w_str(w, "},\"config\":");
    write_config_json(w);
    ag_w_ch(w, '}');
}

/* ---- HTTP handler ---------------------------------------------------- */

K32_EXPORT("k32_handle") int32_t k32_handle(uint32_t ptr, uint32_t len) {
    const char* req = (const char*)(uintptr_t)ptr;
    int64_t now_ms = k32_time_ms();

    /* Parse request line: METHOD SP PATH[?QUERY] LF ... LF LF body */
    uint32_t sp = 0u;
    while (sp < len && req[sp] != ' ') sp++;
    const char* method = req;
    uint32_t mlen = sp;

    uint32_t pstart = (sp < len) ? (sp + 1u) : len;
    uint32_t pend = pstart;
    while (pend < len && req[pend] != ' ' && req[pend] != '\n' && req[pend] != '\r') pend++;

    uint32_t qmark = pstart;
    while (qmark < pend && req[qmark] != '?') qmark++;
    const char* path = req + pstart;
    uint32_t plen = qmark - pstart;
    const char* query = (qmark < pend) ? (req + qmark + 1u) : (req + pend);
    uint32_t qlen = (qmark < pend) ? (pend - qmark - 1u) : 0u;

    /* Find HTTP body after blank line (\n\n or \r\n\r\n) */
    const char* body = req + len;
    uint32_t blen = 0u;
    for (uint32_t i = pend; i + 1u < len; i++) {
        if (req[i] == '\n' && req[i + 1u] == '\n') {
            body = req + i + 2u;
            blen = len - (i + 2u);
            break;
        }
        if (i + 3u < len && req[i] == '\r' && req[i + 1u] == '\n' &&
            req[i + 2u] == '\r' && req[i + 3u] == '\n') {
            body = req + i + 4u;
            blen = len - (i + 4u);
            break;
        }
    }

    int is_get  = mem_eq(method, mlen, "GET");
    int is_post = mem_eq(method, mlen, "POST");

    /* Optional local Mosaico camera JPEG endpoint */
    if (is_get && (mem_eq(path, plen, "/frame.jpg") || mem_eq(path, plen, "/snapshot.jpg"))) {
        int64_t qv = 70;
        (void)param_get_i64(0, 0u, query, qlen, "quality", &qv);
        if (qv < 10) qv = 10;
        if (qv > 95) qv = 95;

        int32_t sz = k32_camera_capture_jpeg(g_jpeg_buf, CAM_JPEG_CAP, (uint32_t)qv);
        g_last_jpeg_sz = sz;
        if (sz <= 0) {
            ag_writer_t w;
            ag_w_init(&w, g_resp_buf, sizeof(g_resp_buf));
            ag_w_str(&w, "{\"ok\":false,\"error\":\"camera_unavailable\",\"code\":");
            ag_w_i64(&w, sz);
            ag_w_str(&w, ",\"hint\":\"on mac-audio use GET /api/v1/nodes/esp32-d1177a/proxy/camera/snapshot or Mac webcam\"}");
            k32_resp_begin(503, "application/json", 16u);
            k32_resp_write(g_resp_buf, w.len);
            k32_resp_end();
            return 503;
        }
        k32_resp_begin(200, "image/jpeg", 10u);
        uint32_t off = 0u;
        while (off < (uint32_t)sz) {
            uint32_t chunk = (uint32_t)sz - off;
            if (chunk > 4096u) chunk = 4096u;
            k32_resp_write(g_jpeg_buf + off, chunk);
            off += chunk;
        }
        k32_resp_end();
        return 200;
    }

    ag_writer_t w;
    ag_w_init(&w, g_resp_buf, sizeof(g_resp_buf));
    int32_t status = 200;

    if (is_get && (mem_eq(path, plen, "/") || mem_eq(path, plen, "/status"))) {
        write_status_json(&w, now_ms);
    } else if (is_post && mem_eq(path, plen, "/detect")) {
        float cx = 0.5f, cy = 0.5f, bw = 0.15f, bh = 0.15f, conf = 0.9f;
        int64_t det_t_ms = now_ms;
        int64_t present = 1;

        int has_cy = param_get_float(body, blen, query, qlen, "cy", &cy);
        (void)param_get_float(body, blen, query, qlen, "cx", &cx);
        (void)param_get_float(body, blen, query, qlen, "w", &bw);
        (void)param_get_float(body, blen, query, qlen, "h", &bh);
        (void)param_get_float(body, blen, query, qlen, "conf", &conf);
        if (!param_get_i64(body, blen, query, qlen, "t_ms", &det_t_ms) || det_t_ms <= 0) {
            det_t_ms = now_ms;
        }
        (void)param_get_i64(body, blen, query, qlen, "present", &present);

        if (present && !has_cy) {
            status = 400;
            ag_w_str(&w, "{\"ok\":false,\"error\":\"missing cy\"}");
        } else {
            detect_result_t r = process_detection(cx, cy, bw, bh, conf, det_t_ms, present != 0, now_ms);
            ag_w_str(&w, "{\"ok\":true,\"tracked\":"); ag_w_str(&w, r.tracked ? "true" : "false");
            ag_w_str(&w, ",\"strum_fired\":"); ag_w_str(&w, r.strum_fired ? "true" : "false");
            ag_w_str(&w, ",\"dir\":\""); ag_w_str(&w, dir_name(r.strum_dir));
            ag_w_str(&w, "\",\"seq\":"); ag_w_u64(&w, r.strum_seq);
            ag_w_str(&w, ",\"emit_rc\":"); ag_w_i64(&w, r.emit_rc);
            ag_w_str(&w, ",\"cy_raw\":"); w_f3(&w, cy);
            ag_w_str(&w, ",\"cy_filt\":"); w_f3(&w, r.cy_filt);
            ag_w_str(&w, ",\"vy\":"); w_f3(&w, r.vy);
            ag_w_str(&w, ",\"zone_y\":"); w_f3(&w, cfg_zone_y);
            ag_w_str(&w, ",\"armed_down\":"); ag_w_str(&w, g_armed_down ? "true" : "false");
            ag_w_str(&w, ",\"armed_up\":"); ag_w_str(&w, g_armed_up ? "true" : "false");
            ag_w_str(&w, ",\"strums\":"); ag_w_u64(&w, g_strum_count);
            ag_w_ch(&w, '}');
        }
    } else if (is_post && mem_eq(path, plen, "/config")) {
        float fv = 0.0f;
        int64_t iv = 0;
        if (param_get_float(body, blen, query, qlen, "zone_y", &fv)) cfg_zone_y = clampf_local(fv, 0.10f, 0.90f);
        if (param_get_float(body, blen, query, qlen, "hyst_y", &fv)) cfg_hyst_y = clampf_local(fv, 0.01f, 0.30f);
        if (param_get_float(body, blen, query, qlen, "min_vy", &fv)) cfg_min_vy = clampf_local(fv, 0.05f, 10.0f);
        if (param_get_float(body, blen, query, qlen, "min_conf", &fv)) cfg_min_conf = clampf_local(fv, 0.05f, 0.99f);
        if (param_get_float(body, blen, query, qlen, "min_cutoff", &fv)) cfg_min_cutoff = clampf_local(fv, 0.10f, 30.0f);
        if (param_get_float(body, blen, query, qlen, "beta", &fv)) cfg_beta = clampf_local(fv, 0.0f, 10.0f);
        if (param_get_float(body, blen, query, qlen, "d_cutoff", &fv)) cfg_d_cutoff = clampf_local(fv, 0.10f, 30.0f);
        if (param_get_float(body, blen, query, qlen, "zone_x_min", &fv)) cfg_zone_x_min = clampf_local(fv, 0.0f, 0.95f);
        if (param_get_float(body, blen, query, qlen, "zone_x_max", &fv)) cfg_zone_x_max = clampf_local(fv, 0.05f, 1.0f);
        if (param_get_i64(body, blen, query, qlen, "debounce_ms", &iv) && iv >= 20 && iv <= 2000) cfg_debounce_ms = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "track_timeout_ms", &iv) && iv >= 50 && iv <= 5000) cfg_track_timeout_ms = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "up_strum", &iv)) cfg_up_strum = iv ? 1u : 0u;
        if (param_get_i64(body, blen, query, qlen, "log_every", &iv) && iv >= 0 && iv <= 1000) cfg_log_every = (uint32_t)iv;

        ag_writer_t lg;
        ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
        ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, now_ms);
        ag_w_str(&lg, " ev=config zone_y="); w_f2(&lg, cfg_zone_y);
        ag_w_str(&lg, " hyst_y="); w_f2(&lg, cfg_hyst_y);
        ag_w_str(&lg, " min_vy="); w_f2(&lg, cfg_min_vy);
        ag_w_str(&lg, " debounce_ms="); ag_w_u64(&lg, cfg_debounce_ms);
        ag_w_str(&lg, " up_strum="); ag_w_u64(&lg, cfg_up_strum);
        k32_log(g_log_buf, lg.len);

        ag_w_str(&w, "{\"ok\":true,\"config\":");
        write_config_json(&w);
        ag_w_ch(&w, '}');
    } else if (is_post && mem_eq(path, plen, "/reset")) {
        reset_tracker();
        int64_t emit_ctrl = 0;
        (void)param_get_i64(body, blen, query, qlen, "emit_ctrl", &emit_ctrl);
        int32_t ctrl_rc = 0;
        if (emit_ctrl) {
            ag_control_msg_t cm;
            cm.seq = ++g_seq;
            cm.t_atom_ms = now_ms;
            cm.action = AG_CTRL_RESET;
            cm.press_ms = 0u;
            uint32_t cn = ag_encode_control(g_ev_buf, sizeof(g_ev_buf), &cm);
            ctrl_rc = (cn > 0u) ? k32_event_emit(AG_TOPIC_CONTROL, AG_TOPIC_CONTROL_LEN, g_ev_buf, cn) : K32_ERR_TOOBIG;
        }
        ag_w_str(&w, "{\"ok\":true,\"reset\":true,\"emit_ctrl\":");
        ag_w_str(&w, emit_ctrl ? "true" : "false");
        ag_w_str(&w, ",\"ctrl_rc\":"); ag_w_i64(&w, ctrl_rc);
        ag_w_ch(&w, '}');
    } else if (is_post && mem_eq(path, plen, "/strum")) {
        int64_t up = 0;
        (void)param_get_i64(body, blen, query, qlen, "up", &up);
        float vy = up ? -2.0f : 2.0f;
        (void)param_get_float(body, blen, query, qlen, "vy", &vy);
        uint8_t dir = (vy < 0.0f) ? STRUM_DIR_UP : STRUM_DIR_DOWN;
        int32_t rc = emit_cam_strum(dir, vy, now_ms, now_ms, "http_strum");
        ag_w_str(&w, "{\"ok\":true,\"strum_fired\":true,\"dir\":\"");
        ag_w_str(&w, dir_name(dir));
        ag_w_str(&w, "\",\"seq\":"); ag_w_u64(&w, g_last_strum_seq);
        ag_w_str(&w, ",\"emit_rc\":"); ag_w_i64(&w, rc);
        ag_w_ch(&w, '}');
    } else {
        status = 404;
        ag_w_str(&w, "{\"ok\":false,\"error\":\"not_found\",\"endpoints\":[\"GET /status\",\"POST /detect\",\"POST /config\",\"POST /reset\",\"POST /strum\",\"GET /frame.jpg\"]}");
    }

    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(g_resp_buf, w.len);
    k32_resp_end();
    return status;
}
