/*
 * airguitar-cam-strum: Real-time (<50 ms, ~25 FPS) on-device ESP-Mosaico
 * Camera + Quantized Tiny-YOLO-Fist-Int8 strumming Wasm pod (geektar).
 *
 * Zero-JPEG hot loop (runs inside k32_tick on ESP-Mosaico esp32-d1177a):
 *   1. Captures native 48x32x3 signed int8 YCbCr directly from the persistent
 *      25 FPS DVP CameraBoard stream via k32_camera_capture_tensor() with
 *      90-deg default rotation (CAM_ROT=90) so physical DOWN maps to +cy in
 *      guitar-playing posture (screen facing player, left-slot cam facing fist).
 *   2. Runs 5-layer Tiny-YOLO-Fist-Int8 via tiny_yolo.h (native 320 MHz
 *      k32_conv3x3_i8 + k32_quantize_i8, ~16-18 ms).
 *   3. Instant velocity-impulse strumming (mode=impulse, default): fires on
 *      the VERY FIRST frame of a downward (or upward) fist flick anywhere in
 *      the active frame band [0.06, 0.94] once |v| >= min_vy AND displacement
 *      from local turnaround >= min_disp, with zero midpoint wait and fast
 *      reversal re-arm + 90 ms debounce. (Classic mode=zone also supported.)
 *   4. Emits standard airguitar.strum locally on esp32-d1177a (<3 ms to
 *      airguitar-neck -> airguitar.play -> Mac CoreAudio airguitar-synth!).
 *
 * HTTP API (port 7000):
 *   GET  / or /status       Live fps, capture_ms, infer_ms, total_ms, state, config
 *   GET  /frame.jpg         On-demand hardware JPEG via k32_camera_capture_jpeg()
 *   POST /detect            External/manual detection override
 *   POST /config            Live-tune rot (0|90|180|270), axis (y|x), invert (0|1),
 *                           mode (impulse|zone), min_vy, min_disp, debounce_ms, etc.
 *   POST /reset             Reset filter & re-arm (optional emit_ctrl=1)
 *   POST /strum             Direct test strum trigger
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"
#include "tiny_yolo.h"
#include "fist_yolo_weights.h"

#ifndef K32_CAM_TENSOR_YCBCR_I8
#define K32_CAM_TENSOR_YCBCR_I8  0u
#define K32_CAM_TENSOR_ROT_0     (0u << 4)
#define K32_CAM_TENSOR_ROT_90    (1u << 4)
#define K32_CAM_TENSOR_ROT_180   (2u << 4)
#define K32_CAM_TENSOR_ROT_270   (3u << 4)
#if defined(__wasm32__)
K32_IMPORT("k32_camera_capture_tensor")
int32_t k32_camera_capture_tensor(int8_t* out, uint32_t out_w, uint32_t out_h, uint32_t flags);
#endif
#endif

#define NOINLINE __attribute__((noinline))

#define TWO_PI_F               6.2831853f
#define CAM_JPEG_CAP           (128u * 1024u)
#define WEIGHTS_BUF_CAP        (24u * 1024u)
#define DEFAULT_SEQ_BASE       100000u

/* Snappy 25 FPS jitter-free impulse defaults (CAM_ROT=90 -> physical DOWN = +cy) */
#define DEF_CAM_ROT            90u
#define DEF_AXIS               0u      /* 0=y (cy), 1=x (cx) */
#define DEF_INVERT             0u      /* 0=normal, 1=invert polarity */
#define DEF_TRIGGER_MODE       1u      /* 1=impulse (instant), 0=zone */
#define DEF_ZONE_Y             0.55f
#define DEF_HYST_Y             0.07f
#define DEF_MIN_VY             0.75f   /* screen heights / sec */
#define DEF_MIN_DISP           0.060f  /* min stroke displacement from turnaround */
#define DEF_REARM_DISP         0.055f  /* upward lift displacement to re-arm */
#define DEF_MIN_CONF           0.45f
#define DEF_DEBOUNCE_MS        160u
#define DEF_MAX_DT_MS          120u    /* skip trigger after transient frame stall */
#define DEF_TRACK_TIMEOUT_MS   500u
#define DEF_UP_STRUM           0u      /* down-strum only by default (opt-in via POST /config?up_strum=1) */
#define DEF_MIN_CUTOFF         5.50f   /* Hz (snappy, minimal phase lag) */
#define DEF_BETA               0.90f   /* fast dynamic tracking */
#define DEF_D_CUTOFF           4.00f   /* Hz */
#define DEF_ZONE_X_MIN         0.00f
#define DEF_ZONE_X_MAX         1.00f
#define DEF_LOG_EVERY          500u
#define DEF_AUTO_CAM           1u
#define DEF_JPEG_Q             50u

#define STRUM_DIR_NONE         0u
#define STRUM_DIR_DOWN         1u
#define STRUM_DIR_UP           2u

/* ---- Linear memory buffers (fits comfortably inside 512 KiB) --------- */
static uint8_t  g_req_buf[2048];
static char     g_resp_buf[2048];
static char     g_ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
static char     g_log_buf[384];
static uint8_t  g_jpeg_buf[CAM_JPEG_CAP];
static uint8_t  g_weights_buf[WEIGHTS_BUF_CAP] __attribute__((aligned(4)));
static ty_model_t g_yolo;
static int8_t   g_img_i8[TY_IN_W * TY_IN_H * 3u];

/* ---- Configuration --------------------------------------------------- */
static uint32_t cfg_cam_rot = DEF_CAM_ROT;
static uint8_t  cfg_axis = DEF_AXIS;             /* 0=y, 1=x */
static uint8_t  cfg_invert = DEF_INVERT;         /* 0=normal, 1=invert */
static uint8_t  cfg_trigger_mode = DEF_TRIGGER_MODE; /* 1=impulse, 0=zone */
static float    cfg_zone_y = DEF_ZONE_Y;
static float    cfg_hyst_y = DEF_HYST_Y;
static float    cfg_min_vy = DEF_MIN_VY;
static float    cfg_min_disp = DEF_MIN_DISP;
static float    cfg_rearm_disp = DEF_REARM_DISP;
static float    cfg_min_conf = DEF_MIN_CONF;
static float    cfg_min_cutoff = DEF_MIN_CUTOFF;
static float    cfg_beta = DEF_BETA;
static float    cfg_d_cutoff = DEF_D_CUTOFF;
static float    cfg_zone_x_min = DEF_ZONE_X_MIN;
static float    cfg_zone_x_max = DEF_ZONE_X_MAX;
static uint32_t cfg_debounce_ms = DEF_DEBOUNCE_MS;
static uint32_t cfg_max_dt_ms = DEF_MAX_DT_MS;
static uint32_t cfg_track_timeout_ms = DEF_TRACK_TIMEOUT_MS;
static uint8_t  cfg_up_strum = DEF_UP_STRUM;
static uint32_t cfg_log_every = DEF_LOG_EVERY;
static uint8_t  cfg_auto_cam = DEF_AUTO_CAM;
static uint32_t cfg_jpeg_q = DEF_JPEG_Q;

/* ---- 1-Euro Filter state --------------------------------------------- */
typedef struct {
    uint8_t initialized;
    float   x_hat;
    float   dx_hat;
} one_euro_t;

static one_euro_t g_filt_x;
static one_euro_t g_filt_y;
static one_euro_t g_filt_p;  /* active strum axis */

/* ---- Tracker & impulse/zone strum state machine ---------------------- */
static uint8_t  g_tracked = 0u;
static uint8_t  g_armed_down = 1u;
static uint8_t  g_armed_up = 1u;

static float    g_raw_cx = 0.0f;
static float    g_raw_cy = 0.0f;
static float    g_raw_w = 0.0f;
static float    g_raw_h = 0.0f;
static float    g_raw_conf = 0.0f;
static float    g_filt_cx = 0.0f;
static float    g_filt_cy = 0.0f;
static float    g_raw_p = 0.0f;
static float    g_filt_p_val = 0.0f;
static float    g_vy = 0.0f;
static float    g_peak_min = 0.5f;   /* highest point before downward stroke */
static float    g_peak_max = 0.5f;   /* lowest point before upward stroke */
static float    g_stroke_low = 0.5f; /* deepest point after down-strum (for re-arm) */
static float    g_stroke_hi = 0.5f;  /* highest point after up-strum (for re-arm) */
static int64_t  g_last_det_t_ms = 0;
static int64_t  g_last_det_node_ms = 0;

/* ---- Counters & on-device vision telemetry --------------------------- */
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

/* ---- On-device camera & Tiny-YOLO metrics ---------------------------- */
static int32_t  g_cam_rc = K32_ERR_NODEV;
static uint32_t g_cam_w = 0u;
static uint32_t g_cam_h = 0u;
static int32_t  g_last_jpeg_sz = 0;
static uint8_t  g_model_source = 0u;
static uint32_t g_cam_frames = 0u;
static uint32_t g_cam_errors = 0u;
static int32_t  g_last_cap_ms = 0;
static int32_t  g_last_dec_ms = 0;
static int32_t  g_last_inf_ms = 0;
static int32_t  g_last_tot_ms = 0;
static int64_t  g_last_frame_ms = 0;
static float    g_fps_ema = 0.0f;
static float    g_last_yolo_conf = 0.0f;
static float    g_last_yolo_cx = 0.0f;
static float    g_last_yolo_cy = 0.0f;
static float    g_last_yolo_w = 0.0f;
static float    g_last_yolo_h = 0.0f;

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

static NOINLINE int starts_with(const char* a, uint32_t alen, const char* pfx) {
    uint32_t plen = str_len(pfx);
    if (alen < plen) return 0;
    for (uint32_t i = 0u; i < plen; i++) {
        if (a[i] != pfx[i]) return 0;
    }
    return 1;
}

static NOINLINE void w_f3(ag_writer_t* w, float v) {
    if (v != v) { ag_w_str(w, "0.000"); return; }
    if (v < 0.0f) { ag_w_ch(w, '-'); v = -v; }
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
    if (v != v) { ag_w_str(w, "0.00"); return; }
    if (v < 0.0f) { ag_w_ch(w, '-'); v = -v; }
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
    if (s[i] == '-') { neg = 1; i++; }
    else if (s[i] == '+') { i++; }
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
    if (s[i] == '-') { neg = 1; i++; }
    else if (s[i] == '+') { i++; }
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
        while (p < len && ((data[p] >= '0' && data[p] <= '9') || data[p] == '-' || data[p] == '+' || data[p] == '.')) p++;
        return parse_float_slice(data + start, p - start, out);
    }
    return 0;
}

static NOINLINE int json_get_str(const char* data, uint32_t len, const char* key,
                                 const char** out_ptr, uint32_t* out_len) {
    if (!data || !key || !out_ptr || !out_len) return 0;
    uint32_t klen = str_len(key);
    if (klen == 0u || len < klen + 5u) return 0;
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
        if (p >= len || data[p] != '"') continue;
        p++;
        uint32_t start = p;
        while (p < len && data[p] != '"') p++;
        if (p >= len) return 0;
        *out_ptr = data + start;
        *out_len = p - start;
        return 1;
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
    if (query_get_slice(query, qlen, key, &s, &sl)) return parse_float_slice(s, sl, out);
    return 0;
}

static NOINLINE int param_get_i64(const char* body, uint32_t blen,
                                  const char* query, uint32_t qlen,
                                  const char* key, int64_t* out) {
    if (blen > 0u && ag_json_get_i64(body, blen, key, out)) return 1;
    const char* s = 0;
    uint32_t sl = 0u;
    if (query_get_slice(query, qlen, key, &s, &sl)) return parse_i64_slice(s, sl, out);
    return 0;
}

static NOINLINE int param_get_str(const char* body, uint32_t blen,
                                  const char* query, uint32_t qlen,
                                  const char* key, const char** out_ptr, uint32_t* out_len) {
    if (blen > 0u && json_get_str(body, blen, key, out_ptr, out_len)) return 1;
    return query_get_slice(query, qlen, key, out_ptr, out_len);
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

static NOINLINE const char* model_src_name(uint8_t s) {
    if (s == 2u) return "blob";
    if (s == 1u) return "embedded";
    return "none";
}

static inline uint32_t cam_rot_flags(uint32_t rot_deg) {
    if (rot_deg == 90u)  return K32_CAM_TENSOR_YCBCR_I8 | K32_CAM_TENSOR_ROT_90;
    if (rot_deg == 180u) return K32_CAM_TENSOR_YCBCR_I8 | K32_CAM_TENSOR_ROT_180;
    if (rot_deg == 270u) return K32_CAM_TENSOR_YCBCR_I8 | K32_CAM_TENSOR_ROT_270;
    return K32_CAM_TENSOR_YCBCR_I8 | K32_CAM_TENSOR_ROT_0;
}

/* ---- 1-Euro Filter --------------------------------------------------- */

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

/* ---- Model loader (optional flash blob -> embedded fallback) --------- */

static NOINLINE void load_fist_model(void) {
    g_model_source = 0u;
    g_yolo.loaded = 0u;

    static const char kBlobName[] = "fist-yolo-weights";
    int32_t bh = k32_blob_open(kBlobName, sizeof(kBlobName) - 1u);
    if (bh >= 0) {
        int32_t bsz = k32_blob_size(bh);
        if (bsz > 16 && (uint32_t)bsz <= WEIGHTS_BUF_CAP) {
            uint32_t got = 0u;
            while (got < (uint32_t)bsz) {
                int32_t n = k32_blob_read(bh, got, g_weights_buf + got, (uint32_t)bsz - got);
                if (n <= 0) break;
                got += (uint32_t)n;
            }
            if (got == (uint32_t)bsz && ty_load_weights(&g_yolo, g_weights_buf, got) == 0) {
                g_model_source = 2u;
            }
        }
        (void)k32_blob_close(bh);
    }

    if (!g_yolo.loaded && FIST_YOLO_WEIGHTS_BYTES <= WEIGHTS_BUF_CAP) {
        for (uint32_t i = 0u; i < FIST_YOLO_WEIGHTS_BYTES; i++) {
            g_weights_buf[i] = FIST_YOLO_EMBEDDED_WEIGHTS[i];
        }
        if (ty_load_weights(&g_yolo, g_weights_buf, FIST_YOLO_WEIGHTS_BYTES) == 0) {
            g_model_source = 1u;
        }
    }
}

/* ---- Strum event emission & structured logging ----------------------- */

static NOINLINE int32_t emit_cam_strum(uint8_t dir, float vy, int64_t det_t_ms,
                                       int64_t node_ms, const char* src) {
    ag_strum_msg_t msg;
    msg.seq = ++g_seq;
    msg.t_atom_ms = node_ms;

    float speed = fabsf_local(vy);
    uint32_t dur_ms = 36u;
    if (speed > 0.1f) {
        float est = 72.0f / speed;
        if (est < 16.0f) est = 16.0f;
        if (est > 110.0f) est = 110.0f;
        dur_ms = (uint32_t)(est + 0.5f);
    }
    msg.press_ms = dur_ms;
    msg.pluck_mask = 0u;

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
    ag_w_str(&lg, " rot="); ag_w_u64(&lg, cfg_cam_rot);
    ag_w_str(&lg, " p="); w_f3(&lg, g_raw_p);
    ag_w_str(&lg, " conf="); w_f2(&lg, g_raw_conf);
    ag_w_str(&lg, " vy="); w_f3(&lg, vy);
    ag_w_str(&lg, " cap_ms="); ag_w_i64(&lg, g_last_cap_ms);
    ag_w_str(&lg, " inf_ms="); ag_w_i64(&lg, g_last_inf_ms);
    ag_w_str(&lg, " emit_rc="); ag_w_i64(&lg, rc);
    k32_log(g_log_buf, lg.len);

    return rc;
}

static NOINLINE void reset_tracker(void) {
    one_euro_reset(&g_filt_x);
    one_euro_reset(&g_filt_y);
    one_euro_reset(&g_filt_p);
    g_tracked = 0u;
    g_armed_down = 1u;
    g_armed_up = 1u;
    g_vy = 0.0f;
    g_peak_min = 0.5f;
    g_peak_max = 0.5f;
    g_stroke_low = 0.5f;
    g_stroke_hi = 0.5f;
    g_last_strum_t_ms = -100000;
}

/* ---- Core fist kinematics update (instant impulse + zone modes) ------ */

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
                                                  int present, int64_t node_ms,
                                                  const char* src_tag) {
    detect_result_t res;
    res.tracked = 0u;
    res.strum_fired = 0u;
    res.strum_dir = STRUM_DIR_NONE;
    res.strum_seq = 0u;
    res.emit_rc = 0;
    res.cy_filt = g_filt_p_val;
    res.vy = 0.0f;

    g_detect_count++;

    if (!present || conf < cfg_min_conf) {
        if (g_tracked && (det_t_ms - g_last_det_t_ms) > (int64_t)cfg_track_timeout_ms) {
            reset_tracker();
        }
        return res;
    }

    cx = clampf_local(cx, 0.0f, 1.0f);
    cy = clampf_local(cy, 0.0f, 1.0f);
    w  = clampf_local(w,  0.0f, 1.0f);
    h  = clampf_local(h,  0.0f, 1.0f);
    conf = clampf_local(conf, 0.0f, 1.0f);

    if (cx < cfg_zone_x_min || cx > cfg_zone_x_max) return res;

    /* Select active strum axis & optional polarity inversion */
    float p = cfg_axis ? cx : cy;
    if (cfg_invert) p = 1.0f - p;

    int64_t dt_ms = g_tracked ? (det_t_ms - g_last_det_t_ms) : 0;
    int stall_frame = (g_tracked && dt_ms > (int64_t)cfg_max_dt_ms) ? 1 : 0;
    if (!g_tracked || dt_ms <= 0 || dt_ms > (int64_t)cfg_track_timeout_ms) {
        one_euro_reset(&g_filt_x);
        one_euro_reset(&g_filt_y);
        one_euro_reset(&g_filt_p);
        g_tracked = 0u;
        stall_frame = 0;
    } else if (stall_frame) {
        /* Clear stale derivative state before one_euro_update so recovery frame never spikes vp_eff */
        one_euro_reset(&g_filt_x);
        one_euro_reset(&g_filt_y);
        one_euro_reset(&g_filt_p);
    }

    float dt_s = (dt_ms > 0) ? ((float)dt_ms * 0.001f) : (1.0f / 25.0f);
    dt_s = clampf_local(dt_s, 0.005f, 0.500f);

    float prev_p_filt = g_filt_p_val;
    float prev_p_raw = g_raw_p;
    uint8_t was_tracked = g_tracked;

    float vx_unused = 0.0f, vy_unused = 0.0f, vp_filt = 0.0f;
    float fx = one_euro_update(&g_filt_x, cx, dt_s, cfg_min_cutoff, cfg_beta, cfg_d_cutoff, &vx_unused);
    float fy = one_euro_update(&g_filt_y, cy, dt_s, cfg_min_cutoff, cfg_beta, cfg_d_cutoff, &vy_unused);
    float fp = one_euro_update(&g_filt_p, p,  dt_s, cfg_min_cutoff, cfg_beta, cfg_d_cutoff, &vp_filt);

    /* Instant 1-frame raw velocity for frame-1 strum onset with zero filter lag */
    float vp_raw = was_tracked ? ((p - prev_p_raw) / dt_s) : 0.0f;
    float vp_eff = vp_raw;
    if (was_tracked && fabsf_local(vp_filt) > fabsf_local(vp_raw) &&
        ((vp_filt > 0.0f && vp_raw >= 0.0f) || (vp_filt < 0.0f && vp_raw <= 0.0f))) {
        vp_eff = vp_filt;
    }

    g_raw_cx = cx;
    g_raw_cy = cy;
    g_raw_w = w;
    g_raw_h = h;
    g_raw_conf = conf;
    g_filt_cx = fx;
    g_filt_cy = fy;
    g_raw_p = p;
    g_filt_p_val = fp;
    g_vy = vp_eff;
    g_last_det_t_ms = det_t_ms;
    g_last_det_node_ms = node_ms;
    g_tracked = 1u;
    g_valid_detect_count++;

    if (!was_tracked || stall_frame) {
        g_peak_min = p;
        g_peak_max = p;
        g_stroke_low = p;
        g_stroke_hi = p;
        if (!was_tracked) {
            if (cfg_trigger_mode == 1u) {
                g_armed_down = 1u;
                g_armed_up = 1u;
            } else {
                g_armed_down = (fp < cfg_zone_y) ? 1u : 0u;
                g_armed_up   = (fp > cfg_zone_y) ? 1u : 0u;
            }
        }
    } else {
        int64_t since_strum = det_t_ms - g_last_strum_t_ms;
        int debounced_ok = (det_t_ms < g_last_strum_t_ms || since_strum >= (int64_t)cfg_debounce_ms) ? 1 : 0;

        if (cfg_trigger_mode == 1u) {
            /* ---- Mode 1: Instant Velocity-Impulse Trigger (zero midpoint lag) ---- */
            if (p < g_peak_min) g_peak_min = p;
            if (p > g_peak_max) g_peak_max = p;

            /* Track stroke extremes and re-arm on small reversal or pause */
            if (!g_armed_down) {
                if (p > g_stroke_low) g_stroke_low = p;
                if ((g_stroke_low - p) >= cfg_rearm_disp) {
                    g_armed_down = 1u;
                    g_peak_min = p;
                }
            }
            if (!g_armed_up) {
                if (p < g_stroke_hi) g_stroke_hi = p;
                if ((p - g_stroke_hi) >= cfg_rearm_disp) {
                    g_armed_up = 1u;
                    g_peak_max = p;
                }
            }

            int in_band = (p >= 0.06f && p <= 0.94f) ? 1 : 0;
            float down_disp = p - g_peak_min;
            float up_disp   = g_peak_max - p;

            if (debounced_ok && in_band && g_armed_down &&
                vp_eff >= cfg_min_vy && down_disp >= cfg_min_disp) {
                g_armed_down = 0u;
                g_armed_up = 1u;
                g_stroke_low = p;
                g_peak_max = p;
                res.emit_rc = emit_cam_strum(STRUM_DIR_DOWN, vp_eff, det_t_ms, node_ms, src_tag);
                res.strum_fired = 1u;
                res.strum_dir = STRUM_DIR_DOWN;
                res.strum_seq = g_last_strum_seq;
            } else if (debounced_ok && in_band && cfg_up_strum && g_armed_up &&
                       vp_eff <= -cfg_min_vy && up_disp >= cfg_min_disp) {
                g_armed_up = 0u;
                g_armed_down = 1u;
                g_stroke_hi = p;
                g_peak_min = p;
                res.emit_rc = emit_cam_strum(STRUM_DIR_UP, vp_eff, det_t_ms, node_ms, src_tag);
                res.strum_fired = 1u;
                res.strum_dir = STRUM_DIR_UP;
                res.strum_seq = g_last_strum_seq;
            }
        } else {
            /* ---- Mode 0: Classic Zone Crossing ---- */
            float upper_arm = cfg_zone_y - cfg_hyst_y;
            float lower_arm = cfg_zone_y + cfg_hyst_y;
            if (fp <= upper_arm) g_armed_down = 1u;
            if (fp >= lower_arm) g_armed_up = 1u;

            int crossed_down = ((prev_p_filt < cfg_zone_y && fp >= cfg_zone_y) ||
                                (prev_p_raw < cfg_zone_y && p >= cfg_zone_y));
            int crossed_up   = ((prev_p_filt > cfg_zone_y && fp <= cfg_zone_y) ||
                                (prev_p_raw > cfg_zone_y && p <= cfg_zone_y));

            if (debounced_ok && g_armed_down && crossed_down && vp_eff >= cfg_min_vy) {
                g_armed_down = 0u;
                g_armed_up = 1u;
                res.emit_rc = emit_cam_strum(STRUM_DIR_DOWN, vp_eff, det_t_ms, node_ms, src_tag);
                res.strum_fired = 1u;
                res.strum_dir = STRUM_DIR_DOWN;
                res.strum_seq = g_last_strum_seq;
            } else if (debounced_ok && cfg_up_strum && g_armed_up && crossed_up && vp_eff <= -cfg_min_vy) {
                g_armed_up = 0u;
                g_armed_down = 1u;
                res.emit_rc = emit_cam_strum(STRUM_DIR_UP, vp_eff, det_t_ms, node_ms, src_tag);
                res.strum_fired = 1u;
                res.strum_dir = STRUM_DIR_UP;
                res.strum_seq = g_last_strum_seq;
            }
        }
    }

    if (!res.strum_fired && cfg_log_every > 0u && (g_valid_detect_count % cfg_log_every) == 0u) {
        ag_writer_t lg;
        ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
        ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, node_ms);
        ag_w_str(&lg, " ev=detect src="); ag_w_str(&lg, src_tag);
        ag_w_str(&lg, " n="); ag_w_u64(&lg, g_valid_detect_count);
        ag_w_str(&lg, " cx="); w_f3(&lg, cx);
        ag_w_str(&lg, " cy="); w_f3(&lg, cy);
        ag_w_str(&lg, " p="); w_f3(&lg, p);
        ag_w_str(&lg, " conf="); w_f2(&lg, conf);
        ag_w_str(&lg, " vy="); w_f3(&lg, vp_eff);
        ag_w_str(&lg, " armed=");
        ag_w_ch(&lg, g_armed_down ? 'D' : '-');
        ag_w_ch(&lg, g_armed_up ? 'U' : '-');
        k32_log(g_log_buf, lg.len);
    }

    res.tracked = 1u;
    res.cy_filt = fp;
    res.vy = vp_eff;
    return res;
}

/* ---- Zero-JPEG native tensor capture + Tiny-YOLO step ---------------- */

static NOINLINE int32_t run_ondevice_frame(int64_t now_ms) {
    int64_t t0 = k32_time_ms();
    int32_t nbytes = k32_camera_capture_tensor(g_img_i8, TY_IN_W, TY_IN_H, cam_rot_flags(cfg_cam_rot));
    int64_t t1 = k32_time_ms();
    g_last_cap_ms = (int32_t)(t1 - t0);
    g_last_dec_ms = 0;

    if (nbytes != (int32_t)(TY_IN_W * TY_IN_H * 3u)) {
        g_cam_errors++;
        return nbytes < 0 ? nbytes : K32_ERR_IO;
    }

    ty_det_t det;
    det.cx = 0.0f; det.cy = 0.0f; det.w = 0.0f; det.h = 0.0f; det.conf = 0.0f;
    det.obj_logit = -10.0f; det.gx = 0u; det.gy = 0u;
    int32_t irc = ty_infer(&g_yolo, g_img_i8, &det, 0);
    int64_t t2 = k32_time_ms();
    g_last_inf_ms = (int32_t)(t2 - t1);
    g_last_tot_ms = (int32_t)(t2 - t0);
    if (irc != 0) {
        g_cam_errors++;
        return irc;
    }

    g_cam_frames++;
    if (g_last_frame_ms > 0 && t2 > g_last_frame_ms) {
        float inst_fps = 1000.0f / (float)(t2 - g_last_frame_ms);
        g_fps_ema = (g_fps_ema <= 0.01f) ? inst_fps : (0.85f * g_fps_ema + 0.15f * inst_fps);
    }
    g_last_frame_ms = t2;

    g_last_yolo_conf = det.conf;
    g_last_yolo_cx = det.cx;
    g_last_yolo_cy = det.cy;
    g_last_yolo_w = det.w;
    g_last_yolo_h = det.h;

    (void)process_detection(det.cx, det.cy, det.w, det.h, det.conf, t2, 1, t2, "mosaico-yolo");

    if (cfg_log_every > 0u && (g_cam_frames % cfg_log_every) == 0u) {
        ag_writer_t lg;
        ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
        ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, now_ms);
        ag_w_str(&lg, " ev=frame n="); ag_w_u64(&lg, g_cam_frames);
        ag_w_str(&lg, " rot="); ag_w_u64(&lg, cfg_cam_rot);
        ag_w_str(&lg, " cap_ms="); ag_w_i64(&lg, g_last_cap_ms);
        ag_w_str(&lg, " inf_ms="); ag_w_i64(&lg, g_last_inf_ms);
        ag_w_str(&lg, " tot_ms="); ag_w_i64(&lg, g_last_tot_ms);
        ag_w_str(&lg, " fps="); w_f2(&lg, g_fps_ema);
        ag_w_str(&lg, " cx="); w_f3(&lg, det.cx);
        ag_w_str(&lg, " cy="); w_f3(&lg, det.cy);
        ag_w_str(&lg, " conf="); w_f2(&lg, det.conf);
        ag_w_str(&lg, " vy="); w_f3(&lg, g_vy);
        k32_log(g_log_buf, lg.len);
    }
    return 0;
}

/* ---- Pod lifecycle exports ------------------------------------------- */

K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(g_req_buf) ? (uint32_t)(uintptr_t)g_req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    uint32_t seq_base = env_u32("SEQ_BASE", DEFAULT_SEQ_BASE);
    uint32_t jitter = (k32_random() & 0x3FFu) * 16u;
    g_seq = seq_base + jitter;

    cfg_cam_rot = env_u32("CAM_ROT", DEF_CAM_ROT);
    if (cfg_cam_rot != 0u && cfg_cam_rot != 90u && cfg_cam_rot != 180u && cfg_cam_rot != 270u) {
        cfg_cam_rot = DEF_CAM_ROT;
    }
    cfg_axis = (uint8_t)(env_u32("AXIS", DEF_AXIS) ? 1u : 0u);
    cfg_invert = (uint8_t)(env_u32("INVERT", DEF_INVERT) ? 1u : 0u);
    cfg_trigger_mode = (uint8_t)(env_u32("TRIGGER_MODE", DEF_TRIGGER_MODE) ? 1u : 0u);
    cfg_zone_y = clampf_local(env_float("ZONE_Y", DEF_ZONE_Y), 0.10f, 0.90f);
    cfg_hyst_y = clampf_local(env_float("HYST_Y", DEF_HYST_Y), 0.01f, 0.30f);
    cfg_min_vy = clampf_local(env_float("MIN_VY", DEF_MIN_VY), 0.05f, 10.0f);
    cfg_min_disp = clampf_local(env_float("MIN_DISP", DEF_MIN_DISP), 0.01f, 0.40f);
    cfg_rearm_disp = clampf_local(env_float("REARM_DISP", DEF_REARM_DISP), 0.01f, 0.40f);
    cfg_min_conf = clampf_local(env_float("MIN_CONF", DEF_MIN_CONF), 0.05f, 0.99f);
    cfg_debounce_ms = env_u32("DEBOUNCE_MS", DEF_DEBOUNCE_MS);
    cfg_max_dt_ms = env_u32("MAX_DT_MS", DEF_MAX_DT_MS);
    cfg_track_timeout_ms = env_u32("TRACK_TIMEOUT_MS", DEF_TRACK_TIMEOUT_MS);
    cfg_up_strum = (uint8_t)(env_u32("UP_STRUM", DEF_UP_STRUM) ? 1u : 0u);
    cfg_log_every = env_u32("LOG_EVERY", DEF_LOG_EVERY);
    cfg_auto_cam = (uint8_t)(env_u32("AUTO_CAM", DEF_AUTO_CAM) ? 1u : 0u);
    cfg_jpeg_q = env_u32("JPEG_Q", DEF_JPEG_Q);
    if (cfg_jpeg_q < 10u) cfg_jpeg_q = 10u;
    if (cfg_jpeg_q > 90u) cfg_jpeg_q = 90u;

    reset_tracker();
    load_fist_model();

    k32_camera_info_t ci;
    ci.width = 0u; ci.height = 0u; ci.pixel_format = 0u; ci.flags = 0u;
    g_cam_rc = k32_camera_info(&ci);
    if (g_cam_rc == 0) {
        g_cam_w = ci.width;
        g_cam_h = ci.height;
    }

    int64_t now_ms = k32_time_ms();
    ag_writer_t lg;
    ag_w_init(&lg, g_log_buf, sizeof(g_log_buf));
    ag_w_str(&lg, "airguitar-cam-strum: t_ms="); ag_w_i64(&lg, now_ms);
    ag_w_str(&lg, " ev=init mode="); ag_w_str(&lg, cfg_trigger_mode ? "impulse" : "zone");
    ag_w_str(&lg, " rot="); ag_w_u64(&lg, cfg_cam_rot);
    ag_w_str(&lg, " axis="); ag_w_str(&lg, cfg_axis ? "x" : "y");
    ag_w_str(&lg, " inv="); ag_w_u64(&lg, cfg_invert);
    ag_w_str(&lg, " min_vy="); w_f2(&lg, cfg_min_vy);
    ag_w_str(&lg, " min_disp="); w_f3(&lg, cfg_min_disp);
    ag_w_str(&lg, " deb="); ag_w_u64(&lg, cfg_debounce_ms);
    ag_w_str(&lg, " cam_rc="); ag_w_i64(&lg, g_cam_rc);
    k32_log(g_log_buf, lg.len);
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();

    if (cfg_auto_cam && g_cam_rc == 0 && g_yolo.loaded) {
        (void)run_ondevice_frame(now_ms);
        return 1;
    }
    if (g_tracked && (now_ms - g_last_det_node_ms) > (int64_t)cfg_track_timeout_ms) {
        reset_tracker();
    }
    return 0;
}

/* ---- JSON builders --------------------------------------------------- */

static NOINLINE void write_config_json(ag_writer_t* w) {
    ag_w_str(w, "{\"auto_cam\":"); ag_w_u64(w, cfg_auto_cam);
    ag_w_str(w, ",\"jpeg_q\":"); ag_w_u64(w, cfg_jpeg_q);
    ag_w_str(w, ",\"rot\":"); ag_w_u64(w, cfg_cam_rot);
    ag_w_str(w, ",\"cam_rot\":"); ag_w_u64(w, cfg_cam_rot);
    ag_w_str(w, ",\"axis\":\""); ag_w_str(w, cfg_axis ? "x" : "y");
    ag_w_str(w, "\",\"invert\":"); ag_w_u64(w, cfg_invert);
    ag_w_str(w, ",\"trigger_mode\":\""); ag_w_str(w, cfg_trigger_mode ? "impulse" : "zone");
    ag_w_str(w, "\",\"zone_y\":"); w_f3(w, cfg_zone_y);
    ag_w_str(w, ",\"hyst_y\":"); w_f3(w, cfg_hyst_y);
    ag_w_str(w, ",\"min_vy\":"); w_f3(w, cfg_min_vy);
    ag_w_str(w, ",\"min_disp\":"); w_f3(w, cfg_min_disp);
    ag_w_str(w, ",\"rearm_disp\":"); w_f3(w, cfg_rearm_disp);
    ag_w_str(w, ",\"min_conf\":"); w_f3(w, cfg_min_conf);
    ag_w_str(w, ",\"debounce_ms\":"); ag_w_u64(w, cfg_debounce_ms);
    ag_w_str(w, ",\"max_dt_ms\":"); ag_w_u64(w, cfg_max_dt_ms);
    ag_w_str(w, ",\"track_timeout_ms\":"); ag_w_u64(w, cfg_track_timeout_ms);
    ag_w_str(w, ",\"up_strum\":"); ag_w_u64(w, cfg_up_strum);
    ag_w_str(w, ",\"min_cutoff\":"); w_f3(w, cfg_min_cutoff);
    ag_w_str(w, ",\"beta\":"); w_f3(w, cfg_beta);
    ag_w_str(w, ",\"d_cutoff\":"); w_f3(w, cfg_d_cutoff);
    ag_w_str(w, ",\"log_every\":"); ag_w_u64(w, cfg_log_every);
    ag_w_ch(w, '}');
}

static NOINLINE void write_status_json(ag_writer_t* w, int64_t now_ms) {
    ag_w_str(w, "{\"ok\":true,\"pod\":\"airguitar-cam-strum\",\"mode\":\"tensor\"");
    ag_w_str(w, ",\"trigger_mode\":\""); ag_w_str(w, cfg_trigger_mode ? "impulse" : "zone");
    ag_w_str(w, "\",\"t_ms\":"); ag_w_i64(w, now_ms);
    ag_w_str(w, ",\"model_loaded\":"); ag_w_str(w, g_yolo.loaded ? "true" : "false");
    ag_w_str(w, ",\"model_source\":\""); ag_w_str(w, model_src_name(g_model_source));
    ag_w_str(w, "\",\"fps\":"); w_f2(w, g_fps_ema);
    ag_w_str(w, ",\"capture_ms\":"); ag_w_i64(w, g_last_cap_ms);
    ag_w_str(w, ",\"decode_ms\":"); ag_w_i64(w, g_last_dec_ms);
    ag_w_str(w, ",\"infer_ms\":"); ag_w_i64(w, g_last_inf_ms);
    ag_w_str(w, ",\"total_ms\":"); ag_w_i64(w, g_last_tot_ms);
    ag_w_str(w, ",\"frames\":"); ag_w_u64(w, g_cam_frames);
    ag_w_str(w, ",\"cam_errors\":"); ag_w_u64(w, g_cam_errors);
    ag_w_str(w, ",\"last_conf\":"); w_f3(w, g_last_yolo_conf);
    ag_w_str(w, ",\"cx\":"); w_f3(w, g_raw_cx);
    ag_w_str(w, ",\"cy\":"); w_f3(w, g_raw_cy);
    ag_w_str(w, ",\"p\":"); w_f3(w, g_raw_p);
    ag_w_str(w, ",\"vy\":"); w_f3(w, g_vy);
    ag_w_str(w, ",\"strum_count\":"); ag_w_u64(w, g_strum_count);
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
    ag_w_str(w, "},\"yolo\":{\"cx\":"); w_f3(w, g_last_yolo_cx);
    ag_w_str(w, ",\"cy\":"); w_f3(w, g_last_yolo_cy);
    ag_w_str(w, ",\"w\":"); w_f3(w, g_last_yolo_w);
    ag_w_str(w, ",\"h\":"); w_f3(w, g_last_yolo_h);
    ag_w_str(w, ",\"conf\":"); w_f3(w, g_last_yolo_conf);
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

    if (starts_with(path, plen, "/airguitar/cam-strum")) {
        path += 20u; plen -= 20u;
    } else if (starts_with(path, plen, "/cam-strum")) {
        path += 10u; plen -= 10u;
    }
    if (plen == 0u) { path = "/"; plen = 1u; }

    const char* body = req + len;
    uint32_t blen = 0u;
    for (uint32_t i = pend; i + 1u < len; i++) {
        if (req[i] == '\n' && req[i + 1u] == '\n') {
            body = req + i + 2u; blen = len - (i + 2u); break;
        }
        if (i + 3u < len && req[i] == '\r' && req[i + 1u] == '\n' &&
            req[i + 2u] == '\r' && req[i + 3u] == '\n') {
            body = req + i + 4u; blen = len - (i + 4u); break;
        }
    }

    int is_get  = mem_eq(method, mlen, "GET");
    int is_post = mem_eq(method, mlen, "POST");

    if (is_get && (mem_eq(path, plen, "/preview.y420") || mem_eq(path, plen, "/preview.raw"))) {
        int64_t rotv = (int64_t)cfg_cam_rot;
        (void)param_get_i64(0, 0u, query, qlen, "rot", &rotv);
        if (rotv != 0 && rotv != 90 && rotv != 180 && rotv != 270) rotv = (int64_t)cfg_cam_rot;
        uint32_t rot = (uint32_t)rotv;

        int64_t wv = (rot == 90u || rot == 270u) ? 128 : 224;
        int64_t hv = (rot == 90u || rot == 270u) ? 224 : 128;
        (void)param_get_i64(0, 0u, query, qlen, "w", &wv);
        (void)param_get_i64(0, 0u, query, qlen, "h", &hv);
        if (wv < 16) wv = 16;
        if (wv > 320) wv = 320;
        if (hv < 16) hv = 16;
        if (hv > 240) hv = 240;
        uint32_t pw = ((uint32_t)wv) & ~1u;
        uint32_t ph = ((uint32_t)hv) & ~1u;
        while (pw * ph * 3u > CAM_JPEG_CAP || (12u + (pw * ph * 3u) / 2u) > 56000u) {
            pw = (pw > 32u) ? ((pw - 16u) & ~1u) : 16u;
            ph = (ph > 32u) ? ((ph - 16u) & ~1u) : 16u;
        }

        int32_t rc = k32_camera_capture_tensor((int8_t*)g_jpeg_buf, pw, ph, cam_rot_flags(rot));
        if (rc <= 0) {
            ag_writer_t w;
            ag_w_init(&w, g_resp_buf, sizeof(g_resp_buf));
            ag_w_str(&w, "{\"ok\":false,\"error\":\"camera_unavailable\",\"code\":");
            ag_w_i64(&w, rc);
            ag_w_ch(&w, '}');
            k32_resp_begin(503, "application/json", 16u);
            k32_resp_write(g_resp_buf, w.len);
            k32_resp_end();
            return 503;
        }

        k32_resp_begin(200, "application/octet-stream", 24u);
        uint8_t hdr[12];
        hdr[0] = 'K'; hdr[1] = '3'; hdr[2] = '2'; hdr[3] = 'Y';
        hdr[4] = (uint8_t)(pw & 0xFFu); hdr[5] = (uint8_t)((pw >> 8) & 0xFFu);
        hdr[6] = (uint8_t)(ph & 0xFFu); hdr[7] = (uint8_t)((ph >> 8) & 0xFFu);
        hdr[8] = (uint8_t)(rot & 0xFFu); hdr[9] = (uint8_t)((rot >> 8) & 0xFFu);
        hdr[10] = 1u; hdr[11] = 0u; /* fmt=1: YCbCr 4:2:0 u8 */
        k32_resp_write(hdr, 12u);

        const int8_t* src = (const int8_t*)g_jpeg_buf;
        uint8_t* chunk = (uint8_t*)g_resp_buf;
        uint32_t npix = pw * ph;
        uint32_t pos = 0u;
        while (pos < npix) {
            uint32_t n = npix - pos;
            if (n > sizeof(g_resp_buf)) n = sizeof(g_resp_buf);
            for (uint32_t i = 0u; i < n; i++) {
                chunk[i] = (uint8_t)((int32_t)src[(pos + i) * 3u] + 128);
            }
            k32_resp_write(chunk, n);
            pos += n;
        }

        uint32_t cw = pw >> 1;
        uint32_t ch = ph >> 1;
        for (uint32_t plane = 1u; plane <= 2u; plane++) {
            uint32_t out_n = 0u;
            for (uint32_t y = 0u; y < ch; y++) {
                uint32_t row_off = (y << 1) * pw;
                for (uint32_t x = 0u; x < cw; x++) {
                    uint32_t idx = (row_off + (x << 1)) * 3u + plane;
                    chunk[out_n++] = (uint8_t)((int32_t)src[idx] + 128);
                    if (out_n == sizeof(g_resp_buf)) {
                        k32_resp_write(chunk, out_n);
                        out_n = 0u;
                    }
                }
            }
            if (out_n > 0u) {
                k32_resp_write(chunk, out_n);
            }
        }
        k32_resp_end();
        return 200;
    }

    if (is_get && (mem_eq(path, plen, "/frame.jpg") || mem_eq(path, plen, "/snapshot.jpg"))) {
        int64_t qv = (int64_t)cfg_jpeg_q;
        (void)param_get_i64(0, 0u, query, qlen, "quality", &qv);
        if (qv < 10) qv = 10;
        if (qv > 90) qv = 90;
        int32_t sz = k32_camera_capture_jpeg(g_jpeg_buf, CAM_JPEG_CAP, (uint32_t)qv);
        g_last_jpeg_sz = sz;
        if (sz <= 0) {
            ag_writer_t w;
            ag_w_init(&w, g_resp_buf, sizeof(g_resp_buf));
            ag_w_str(&w, "{\"ok\":false,\"error\":\"camera_unavailable\",\"code\":");
            ag_w_i64(&w, sz);
            ag_w_ch(&w, '}');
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
        int has_cx = param_get_float(body, blen, query, qlen, "cx", &cx);
        (void)param_get_float(body, blen, query, qlen, "w", &bw);
        (void)param_get_float(body, blen, query, qlen, "h", &bh);
        (void)param_get_float(body, blen, query, qlen, "conf", &conf);
        if (!param_get_i64(body, blen, query, qlen, "t_ms", &det_t_ms) || det_t_ms <= 0) {
            det_t_ms = now_ms;
        }
        (void)param_get_i64(body, blen, query, qlen, "present", &present);

        if (present && !has_cy && !has_cx) {
            status = 400;
            ag_w_str(&w, "{\"ok\":false,\"error\":\"missing cy/cx\"}");
        } else {
            detect_result_t r = process_detection(cx, cy, bw, bh, conf, det_t_ms, present != 0, now_ms, "http_detect");
            ag_w_str(&w, "{\"ok\":true,\"tracked\":"); ag_w_str(&w, r.tracked ? "true" : "false");
            ag_w_str(&w, ",\"strum_fired\":"); ag_w_str(&w, r.strum_fired ? "true" : "false");
            ag_w_str(&w, ",\"dir\":\""); ag_w_str(&w, dir_name(r.strum_dir));
            ag_w_str(&w, "\",\"seq\":"); ag_w_u64(&w, r.strum_seq);
            ag_w_str(&w, ",\"emit_rc\":"); ag_w_i64(&w, r.emit_rc);
            ag_w_str(&w, ",\"p_raw\":"); w_f3(&w, g_raw_p);
            ag_w_str(&w, ",\"cy_filt\":"); w_f3(&w, r.cy_filt);
            ag_w_str(&w, ",\"vy\":"); w_f3(&w, r.vy);
            ag_w_str(&w, ",\"armed_down\":"); ag_w_str(&w, g_armed_down ? "true" : "false");
            ag_w_str(&w, ",\"armed_up\":"); ag_w_str(&w, g_armed_up ? "true" : "false");
            ag_w_str(&w, ",\"strums\":"); ag_w_u64(&w, g_strum_count);
            ag_w_ch(&w, '}');
        }
    } else if (is_post && mem_eq(path, plen, "/config")) {
        float fv = 0.0f;
        int64_t iv = 0;
        const char* sv = 0;
        uint32_t sl = 0u;
        int reset_needed = 0;

        if (param_get_i64(body, blen, query, qlen, "auto_cam", &iv)) cfg_auto_cam = iv ? 1u : 0u;
        if (param_get_i64(body, blen, query, qlen, "jpeg_q", &iv) && iv >= 10 && iv <= 90) cfg_jpeg_q = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "rot", &iv) ||
            param_get_i64(body, blen, query, qlen, "cam_rot", &iv)) {
            if (iv == 0 || iv == 90 || iv == 180 || iv == 270) {
                cfg_cam_rot = (uint32_t)iv;
                reset_needed = 1;
            }
        }
        if (param_get_str(body, blen, query, qlen, "axis", &sv, &sl)) {
            if (mem_eq(sv, sl, "x") || mem_eq(sv, sl, "1")) { cfg_axis = 1u; reset_needed = 1; }
            else if (mem_eq(sv, sl, "y") || mem_eq(sv, sl, "0")) { cfg_axis = 0u; reset_needed = 1; }
        } else if (param_get_i64(body, blen, query, qlen, "axis", &iv)) {
            cfg_axis = iv ? 1u : 0u; reset_needed = 1;
        }
        if (param_get_i64(body, blen, query, qlen, "invert", &iv)) {
            cfg_invert = iv ? 1u : 0u; reset_needed = 1;
        }
        if (param_get_str(body, blen, query, qlen, "mode", &sv, &sl) ||
            param_get_str(body, blen, query, qlen, "trigger_mode", &sv, &sl)) {
            if (mem_eq(sv, sl, "impulse") || mem_eq(sv, sl, "1")) { cfg_trigger_mode = 1u; reset_needed = 1; }
            else if (mem_eq(sv, sl, "zone") || mem_eq(sv, sl, "0")) { cfg_trigger_mode = 0u; reset_needed = 1; }
        } else if (param_get_i64(body, blen, query, qlen, "mode", &iv) ||
                   param_get_i64(body, blen, query, qlen, "trigger_mode", &iv)) {
            cfg_trigger_mode = iv ? 1u : 0u; reset_needed = 1;
        }
        if (param_get_float(body, blen, query, qlen, "zone_y", &fv)) cfg_zone_y = clampf_local(fv, 0.10f, 0.90f);
        if (param_get_float(body, blen, query, qlen, "hyst_y", &fv)) cfg_hyst_y = clampf_local(fv, 0.01f, 0.30f);
        if (param_get_float(body, blen, query, qlen, "min_vy", &fv)) cfg_min_vy = clampf_local(fv, 0.05f, 10.0f);
        if (param_get_float(body, blen, query, qlen, "min_disp", &fv)) cfg_min_disp = clampf_local(fv, 0.01f, 0.40f);
        if (param_get_float(body, blen, query, qlen, "rearm_disp", &fv)) cfg_rearm_disp = clampf_local(fv, 0.01f, 0.40f);
        if (param_get_float(body, blen, query, qlen, "min_conf", &fv)) cfg_min_conf = clampf_local(fv, 0.05f, 0.99f);
        if (param_get_float(body, blen, query, qlen, "min_cutoff", &fv)) cfg_min_cutoff = clampf_local(fv, 0.10f, 30.0f);
        if (param_get_float(body, blen, query, qlen, "beta", &fv)) cfg_beta = clampf_local(fv, 0.0f, 10.0f);
        if (param_get_float(body, blen, query, qlen, "d_cutoff", &fv)) cfg_d_cutoff = clampf_local(fv, 0.10f, 30.0f);
        if (param_get_float(body, blen, query, qlen, "zone_x_min", &fv)) cfg_zone_x_min = clampf_local(fv, 0.0f, 0.95f);
        if (param_get_float(body, blen, query, qlen, "zone_x_max", &fv)) cfg_zone_x_max = clampf_local(fv, 0.05f, 1.0f);
        if (param_get_i64(body, blen, query, qlen, "debounce_ms", &iv) && iv >= 20 && iv <= 2000) cfg_debounce_ms = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "max_dt_ms", &iv) && iv >= 40 && iv <= 2000) cfg_max_dt_ms = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "track_timeout_ms", &iv) && iv >= 50 && iv <= 5000) cfg_track_timeout_ms = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "up_strum", &iv)) cfg_up_strum = iv ? 1u : 0u;
        if (param_get_i64(body, blen, query, qlen, "log_every", &iv) && iv >= 0 && iv <= 1000) cfg_log_every = (uint32_t)iv;
        if (param_get_i64(body, blen, query, qlen, "reload_model", &iv) && iv) load_fist_model();
        if (reset_needed) reset_tracker();

        ag_w_str(&w, "{\"ok\":true,\"model_source\":\""); ag_w_str(&w, model_src_name(g_model_source));
        ag_w_str(&w, "\",\"config\":");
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
        ag_w_str(&w, "{\"ok\":false,\"error\":\"not_found\",\"endpoints\":[\"GET /status\",\"GET /frame.jpg\",\"POST /detect\",\"POST /config\",\"POST /reset\",\"POST /strum\"]}");
    }

    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(g_resp_buf, w.len);
    k32_resp_end();
    return status;
}
