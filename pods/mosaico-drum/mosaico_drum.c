/*
 * geektar-mosaico-drum: Modular, parameterized ESP-Mosaico (ESP32-S31)
 * 480x480 AMOLED Drum Pad Wasm pod for the multi-Mosaico kube32 drum kit.
 *
 * One compiled Wasm binary supports all 8 drum voices via DRUM_PAD env var
 * (or live tap on the top-left HUD pill, or HTTP POST /config?pad=...):
 *   0=kick, 1=snare, 2=chh, 3=ohh, 4=clap, 5=tom_hi, 6=tom_lo, 7=crash
 *
 * Dual triggering at 100 Hz (k32_tick returns 1):
 *   1. 5-point capacitive multi-touch drum head (k32_touch_read(pts, 5)):
 *      velocity 100 at center -> 78 at rim, 45 ms per-finger bounce guard,
 *      supports rapid two-hand / multi-finger rolls.
 *   2. Onboard BMI270 IMU (I2C0 0x69) physical knock/stomp trigger:
 *      high-pass jerk |da| > 8.5 m/s^2, 110 ms refractory + touch-hit
 *      suppression so screen taps never double-fire; toggleable on HUD.
 *
 * Event bus (airguitar_proto.h):
 *   Publishes: airguitar.drums  ({"v":1,"inst":"drums","seq":..,"pad":..,"vel":..,"t_dev":..})
 *
 * HTTP endpoints (port 7000):
 *   GET  / or /status
 *   POST /hit?vel=100
 *   POST /config?pad=kick&imu=1&thresh=85
 */
#include "k32_app_abi.h"
#include "../common/airguitar_proto.h"
#include "../neck/bmi270_wasm.h"

#define NOINLINE __attribute__((noinline))

/* ---- Display layout (480x480 AMOLED, RGB565) ------------------------- */
#define DISP_W_DEFAULT       480
#define DISP_H_DEFAULT       480
#define HUD_H                80
#define DRUM_CX              240
#define DRUM_CY              284
#define DRUM_R_OUT           184
#define DRUM_R_IN            162

/* Trigger timing & physics */
#define TOUCH_DEBOUNCE_MS    45
#define TOUCH_MATCH_DIST     48
#define IMU_REFRACT_MS       110
#define FLASH_DURATION_MS    110
#define MAX_FINGERS          5u

/* RGB565 palette */
#define C_BG_BLACK           0x0841u
#define C_BG_HUD             0x10A2u
#define C_HUD_DIVIDER        0x39E7u
#define C_HOOP               0xBDF7u
#define C_WHITE              0xFFFFu
#define C_BLACK              0x0000u
#define C_GRAY               0x9CD3u
#define C_DIM                0x5AEBu
#define C_GREEN              0x07E8u
#define C_GREEN_BG           0x0320u
#define C_PILL_OFF           0x2104u
#define C_GOLD               0xFFE0u

typedef struct {
    const char* label;   /* Uppercase HUD / drum head label (<= 6 chars) */
    uint16_t    rim;     /* Vivid ring color */
    uint16_t    fill;    /* Deep idle drum head color */
    uint16_t    flash;   /* Bright hit-flash color */
    uint16_t    badge;   /* Dark HUD pill background */
} drum_theme_t;

static const drum_theme_t kDrumThemes[AG_DRUM_NUM_PADS] = {
    /* 0: kick   */ { "KICK",   0xFB00u, 0x6000u, 0xFFE0u, 0x5000u },
    /* 1: snare  */ { "SNARE",  0x07FFu, 0x02B1u, 0xFFFFu, 0x0249u },
    /* 2: chh    */ { "CHH",    0xFFE0u, 0x6B00u, 0xFFFFu, 0x5280u },
    /* 3: ohh    */ { "OHH",    0xFD20u, 0x6180u, 0xFFF0u, 0x4940u },
    /* 4: clap   */ { "CLAP",   0xF81Fu, 0x6010u, 0xFFFFu, 0x480Cu },
    /* 5: tom_hi */ { "TOM HI", 0xB81Fu, 0x4010u, 0xFDBFu, 0x380Cu },
    /* 6: tom_lo */ { "TOM LO", 0x4B7Fu, 0x1931u, 0x9F7Fu, 0x10CCu },
    /* 7: crash  */ { "CRASH",  0x07E8u, 0x0324u, 0xD7FFu, 0x0282u }
};

/* 10-band smooth octagonal/circular drum silhouette offsets (half-widths) */
typedef struct {
    int16_t y_off;
    int16_t h;
    int16_t hw;
} circle_band_t;

static const circle_band_t kOuterBands[9] = {
    { -184, 22,  92 },
    { -162, 26, 134 },
    { -136, 30, 162 },
    { -106, 40, 178 },
    {  -66,132, 184 },
    {   66, 40, 178 },
    {  106, 30, 162 },
    {  136, 26, 134 },
    {  162, 22,  92 }
};

static const circle_band_t kInnerBands[9] = {
    { -162, 20,  78 },
    { -142, 22, 116 },
    { -120, 26, 142 },
    {  -94, 36, 156 },
    {  -58,116, 162 },
    {   58, 36, 156 },
    {   94, 26, 142 },
    {  120, 22, 116 },
    {  142, 20,  78 }
};

/* ---- Pod buffers & state --------------------------------------------- */
static uint8_t req_buf[1024];
static char out_buf[1024];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
/* Scratch RGB565 buffer for single-call k32_display_blit (max 156x25 = 3900 px) */
static uint16_t g_blit_buf[160u * 25u];

static bmi270_wasm_t g_imu;
static int32_t g_disp_w = DISP_W_DEFAULT;
static int32_t g_disp_h = DISP_H_DEFAULT;
static int32_t g_disp_ok = 0;
static int32_t g_touch_ok = 0;

/* Drum config & counters */
static uint8_t g_pad = AG_DRUM_KICK;
static uint8_t g_imu_enabled = 1u;
static float g_imu_thresh_ms2 = 8.5f;
static uint32_t g_seq = 300000u;
static uint32_t g_hit_count = 0u;
static uint8_t g_last_vel = 0u;
static float g_imu_peak_da = 0.0f;

/* Multi-finger tracking for 100 Hz drum rolls */
typedef struct {
    uint8_t active;
    int32_t x;
    int32_t y;
    int64_t last_fire_ms;
} finger_slot_t;

static finger_slot_t g_fingers[MAX_FINGERS];
static k32_touch_point_t g_pts[MAX_FINGERS];
static uint32_t g_touch_count = 0u;
static uint8_t g_pad_tap_latched = 0u;
static uint8_t g_imu_tap_latched = 0u;

/* IMU high-pass jerk state */
static uint8_t g_imu_has_prev = 0u;
static float g_prev_ax = 0.0f, g_prev_ay = 0.0f, g_prev_az = 0.0f;
static int64_t g_last_imu_fire_ms = -1000;
static int64_t g_last_touch_hit_ms = -1000;

/* Flash & UI dirty state */
static int64_t g_flash_until_ms = 0;
static uint8_t g_ui_inited = 0u;
static uint8_t g_ui_pad = 0xFFu;
static uint8_t g_ui_imu_st = 0xFFu;
static uint8_t g_ui_flash = 0xFFu;
static uint32_t g_ui_hits = 0xFFFFFFFFu;
static uint8_t g_ui_vel = 0xFFu;

/* ---- Freestanding string / math helpers ------------------------------ */
static uint32_t slen(const char* s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
}

static char to_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int str_eq_ci(const char* a, uint32_t alen, const char* b) {
    uint32_t blen = slen(b);
    if (alen != blen) return 0;
    for (uint32_t i = 0u; i < alen; i++) {
        if (to_lower(a[i]) != to_lower(b[i])) return 0;
    }
    return 1;
}

static float fast_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float g = x * 0.5f;
    if (g < 1.0f) g = 1.0f;
    for (int i = 0; i < 6; i++) g = 0.5f * (g + x / g);
    return g;
}

static void put_n(const char* s, uint32_t n) {
    while (n-- && out_len < sizeof(out_buf)) out_buf[out_len++] = *s++;
}

static void put(const char* s) { put_n(s, slen(s)); }

static void put_ch(char c) {
    if (out_len < sizeof(out_buf)) out_buf[out_len++] = c;
}

static void put_u64(uint64_t v) {
    char t[24];
    int n = 0;
    do { t[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (n > 0) put_ch(t[--n]);
}

static void put_i64(int64_t v) {
    if (v < 0) {
        put_ch('-');
        uint64_t mag = (uint64_t)(-(v + 1)) + 1u;
        put_u64(mag);
    } else {
        put_u64((uint64_t)v);
    }
}

static void log_out(void) {
    if (out_len > 0u) k32_log(out_buf, out_len);
}

static int parse_pad_spec(const char* s, uint32_t n, uint8_t* out_pad) {
    if (n == 1u && s[0] >= '0' && s[0] <= '7') {
        *out_pad = (uint8_t)(s[0] - '0');
        return 1;
    }
    if (str_eq_ci(s, n, "kick") || str_eq_ci(s, n, "bd")) { *out_pad = AG_DRUM_KICK; return 1; }
    if (str_eq_ci(s, n, "snare") || str_eq_ci(s, n, "sd")) { *out_pad = AG_DRUM_SNARE; return 1; }
    if (str_eq_ci(s, n, "chh") || str_eq_ci(s, n, "hihat")) { *out_pad = AG_DRUM_CHH; return 1; }
    if (str_eq_ci(s, n, "ohh")) { *out_pad = AG_DRUM_OHH; return 1; }
    if (str_eq_ci(s, n, "clap")) { *out_pad = AG_DRUM_CLAP; return 1; }
    if (str_eq_ci(s, n, "tom_hi") || str_eq_ci(s, n, "tom-hi") || str_eq_ci(s, n, "tomhi")) { *out_pad = AG_DRUM_TOM_HI; return 1; }
    if (str_eq_ci(s, n, "tom_lo") || str_eq_ci(s, n, "tom-lo") || str_eq_ci(s, n, "tomlo")) { *out_pad = AG_DRUM_TOM_LO; return 1; }
    if (str_eq_ci(s, n, "crash") || str_eq_ci(s, n, "cym")) { *out_pad = AG_DRUM_CRASH; return 1; }
    return 0;
}

static int32_t env_int(const char* key, int32_t def) {
    char b[16];
    int32_t n = k32_env_get(key, slen(key), b, sizeof(b) - 1u);
    if (n <= 0) return def;
    int32_t i = 0, neg = 0, v = 0;
    if (b[0] == '-') { neg = 1; i = 1; }
    if (i >= n) return def;
    for (; i < n; i++) {
        if (b[i] < '0' || b[i] > '9') return def;
        v = v * 10 + (b[i] - '0');
    }
    return neg ? -v : v;
}

static void set_active_pad(uint8_t new_pad) {
    if (new_pad >= AG_DRUM_NUM_PADS) new_pad = AG_DRUM_KICK;
    g_pad = new_pad;
    uint32_t base = 300000u + (uint32_t)g_pad * 10000u;
    if (g_seq < base || g_seq >= base + 10000u) {
        g_seq = base;
    }
}

/* ---- Compact 3x5 scaled block font (single-call k32_display_blit) ---- */
static uint16_t big_glyph_bits(char c) {
    switch (c) {
        case '0': return 0x7B6Fu;
        case '1': return 0x2492u;
        case '2': return 0x73E7u;
        case '3': return 0x739Fu;
        case '4': return 0x5BC9u;
        case '5': return 0x79CFu;
        case '6': return 0x79EFu;
        case '7': return 0x7249u;
        case '8': return 0x7BEFu;
        case '9': return 0x7BCFu;
        case ':': return 0x0410u;
        case '-': return 0x00E0u;
        case '/': return 0x12A4u;
        case 'A': return 0x7BEAu;
        case 'C': return 0x7927u;
        case 'D': return 0x6B6Eu;
        case 'E': return 0x79E7u;
        case 'F': return 0x79E4u;
        case 'H': return 0x5BEAu;
        case 'I': return 0x7497u;
        case 'K': return 0x5AEAu;
        case 'L': return 0x4927u;
        case 'M': return 0x5FF5u;
        case 'N': return 0x7B6Du;
        case 'O': return 0x7B6Fu;
        case 'P': return 0x7BE4u;
        case 'R': return 0x7BEAu;
        case 'S': return 0x79CFu;
        case 'T': return 0x7492u;
        case 'U': return 0x5B6Fu;
        case 'V': return 0x5B6Au;
        default:  return 0x0000u;
    }
}

static NOINLINE void draw_big_str(int32_t x, int32_t y, const char* s, int32_t scale, uint16_t fg, uint16_t bg) {
    uint32_t n = slen(s);
    if (n == 0u || scale <= 0) return;
    int32_t adv = 4 * scale;
    int32_t w = (int32_t)n * adv - scale;
    int32_t h = 5 * scale;
    if (w <= 0 || h <= 0 || (uint32_t)(w * h) > (uint32_t)(sizeof(g_blit_buf) / sizeof(g_blit_buf[0]))) {
        return;
    }
    uint32_t total = (uint32_t)(w * h);
    for (uint32_t i = 0u; i < total; i++) g_blit_buf[i] = bg;

    for (uint32_t ci = 0u; ci < n; ci++) {
        uint16_t bits = big_glyph_bits(s[ci]);
        int32_t gx0 = (int32_t)ci * adv;
        for (int32_t row = 0; row < 5; row++) {
            uint16_t rbits = (uint16_t)((bits >> ((4 - row) * 3)) & 7u);
            if (!rbits) continue;
            for (int32_t col = 0; col < 3; col++) {
                if (!(rbits & (4u >> col))) continue;
                int32_t px0 = gx0 + col * scale;
                int32_t py0 = row * scale;
                for (int32_t sy = 0; sy < scale; sy++) {
                    uint16_t* dst = g_blit_buf + (py0 + sy) * w + px0;
                    for (int32_t sx = 0; sx < scale; sx++) dst[sx] = fg;
                }
            }
        }
    }
    (void)k32_display_blit(x, y, w, h, g_blit_buf);
}

/* ---- Display rendering (fast dirty-region & blit) -------------------- */
static void draw_circle_bands(const circle_band_t* bands, uint32_t n, uint16_t color) {
    for (uint32_t i = 0u; i < n; i++) {
        (void)k32_display_rect(DRUM_CX - bands[i].hw, DRUM_CY + bands[i].y_off,
                               bands[i].hw * 2, bands[i].h, color);
    }
}

/* Fast hit-flash ring: redraws ONLY the outer rim ring (leaving inner drum
 * head untouched) -> fast QSPI for rapid multi-finger rolls! */
static NOINLINE void draw_drum_rim(uint8_t flashing) {
    const drum_theme_t* th = &kDrumThemes[g_pad];
    uint16_t rim_col = flashing ? th->flash : th->rim;
    /* Top & bottom arcs of ring */
    (void)k32_display_rect(DRUM_CX - 92,  DRUM_CY - 184, 184, 22, rim_col);
    (void)k32_display_rect(DRUM_CX - 134, DRUM_CY - 162, 268, 20, rim_col);
    (void)k32_display_rect(DRUM_CX - 134, DRUM_CY + 142, 268, 20, rim_col);
    (void)k32_display_rect(DRUM_CX - 92,  DRUM_CY + 162, 184, 22, rim_col);
    /* Left & right side arcs of ring */
    (void)k32_display_rect(DRUM_CX - 184, DRUM_CY - 66, 22, 132, rim_col);
    (void)k32_display_rect(DRUM_CX + 162, DRUM_CY - 66, 22, 132, rim_col);
    /* Diagonal corner bridges */
    (void)k32_display_rect(DRUM_CX - 178, DRUM_CY - 106, 24, 40, rim_col);
    (void)k32_display_rect(DRUM_CX + 154, DRUM_CY - 106, 24, 40, rim_col);
    (void)k32_display_rect(DRUM_CX - 178, DRUM_CY + 66,  24, 40, rim_col);
    (void)k32_display_rect(DRUM_CX + 154, DRUM_CY + 66,  24, 40, rim_col);
    /* Divider bar flash */
    (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, flashing ? th->flash : C_HUD_DIVIDER);
}

static NOINLINE void draw_drum_center_text(uint8_t flashing) {
    const drum_theme_t* th = &kDrumThemes[g_pad];
    uint16_t bg = th->fill;
    uint16_t fg = flashing ? th->flash : C_WHITE;
    const char* lbl = th->label;
    uint32_t len = slen(lbl);
    int32_t scale = (len <= 5u) ? 5 : 4;
    int32_t w = (int32_t)len * (4 * scale) - scale;
    int32_t h = 5 * scale;
    (void)k32_display_rect(DRUM_CX - 120, DRUM_CY - 44, 240, 48, bg);
    draw_big_str(DRUM_CX - (w / 2), DRUM_CY - 20 - (h / 2), lbl, scale, fg, bg);
}

static NOINLINE void draw_hit_counter(void) {
    const drum_theme_t* th = &kDrumThemes[g_pad];
    uint16_t bg = th->fill;
    char hbuf[10];
    uint32_t c = g_hit_count % 10000u;
    hbuf[0] = 'H'; hbuf[1] = 'I'; hbuf[2] = 'T'; hbuf[3] = ' ';
    hbuf[4] = (char)('0' + ((c / 1000u) % 10u));
    hbuf[5] = (char)('0' + ((c / 100u) % 10u));
    hbuf[6] = (char)('0' + ((c / 10u) % 10u));
    hbuf[7] = (char)('0' + (c % 10u));
    hbuf[8] = '\0';
    draw_big_str(DRUM_CX - 47, DRUM_CY + 24, hbuf, 3, th->rim, bg);

    /* Velocity bar (y = DRUM_CY + 56..70, width 180 px) */
    int32_t bx0 = DRUM_CX - 90;
    int32_t bw = 180;
    int32_t fill_w = ((int32_t)g_last_vel * (bw - 4)) / 100;
    (void)k32_display_rect(bx0, DRUM_CY + 56, bw, 14, C_BG_BLACK);
    if (fill_w > 0) {
        (void)k32_display_rect(bx0 + 2, DRUM_CY + 58, fill_w, 10, th->flash);
    }
}

static NOINLINE void draw_hud_pad_pill(void) {
    const drum_theme_t* th = &kDrumThemes[g_pad];
    (void)k32_display_rect(8, 10, 268, 56, th->badge);
    char pstr[12];
    pstr[0] = 'P'; pstr[1] = 'A'; pstr[2] = 'D'; pstr[3] = ':'; pstr[4] = ' ';
    uint32_t i = 0u;
    while (th->label[i] && i < 6u) { pstr[5u + i] = th->label[i]; i++; }
    pstr[5u + i] = '\0';
    int32_t w = (int32_t)(5u + i) * 12 - 3;
    draw_big_str(8 + (268 - w) / 2, 30, pstr, 3, th->rim, th->badge);
}

static NOINLINE void draw_hud_imu_pill(void) {
    uint8_t st = (!g_imu.ready) ? 2u : (g_imu_enabled ? 1u : 0u);
    uint16_t bg = (st == 1u) ? C_GREEN_BG : C_PILL_OFF;
    uint16_t fg = (st == 1u) ? C_GREEN : ((st == 0u) ? C_GRAY : C_DIM);
    const char* txt = (st == 1u) ? "IMU ON" : ((st == 0u) ? "IMU OFF" : "IMU N/A");
    (void)k32_display_rect(288, 10, 184, 56, bg);
    int32_t w = (int32_t)slen(txt) * 12 - 3;
    draw_big_str(288 + (184 - w) / 2, 30, txt, 3, fg, bg);
    g_ui_imu_st = st;
}

static NOINLINE void draw_full_screen(void) {
    if (!g_disp_ok) return;
    const drum_theme_t* th = &kDrumThemes[g_pad];
    (void)k32_display_rect(0, 0, g_disp_w, HUD_H - 3, C_BG_HUD);
    (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, C_HUD_DIVIDER);
    (void)k32_display_rect(0, HUD_H, g_disp_w, g_disp_h - HUD_H, C_BG_BLACK);

    draw_hud_pad_pill();
    draw_hud_imu_pill();

    /* Full drum silhouette */
    draw_circle_bands(kOuterBands, 9u, th->rim);
    draw_circle_bands(kInnerBands, 9u, th->fill);
    draw_drum_center_text(0u);
    draw_hit_counter();

    g_ui_pad = g_pad;
    g_ui_flash = 0u;
    g_ui_hits = g_hit_count;
    g_ui_vel = g_last_vel;
    g_ui_inited = 1u;
}

/* Incremental display update: AT MOST ONE dirty widget per tick */
static NOINLINE void update_display(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited || g_ui_pad != g_pad) {
        draw_full_screen();
        return;
    }

    uint8_t want_flash = (now_ms < g_flash_until_ms) ? 1u : 0u;
    if (want_flash != g_ui_flash) {
        draw_drum_rim(want_flash);
        draw_drum_center_text(want_flash);
        g_ui_flash = want_flash;
        return;
    }

    uint8_t imu_st = (!g_imu.ready) ? 2u : (g_imu_enabled ? 1u : 0u);
    if (imu_st != g_ui_imu_st) {
        draw_hud_imu_pill();
        return;
    }

    if (g_ui_hits != g_hit_count || g_ui_vel != g_last_vel) {
        draw_hit_counter();
        g_ui_hits = g_hit_count;
        g_ui_vel = g_last_vel;
    }
}

/* ---- Emit airguitar.drums & structured logging ----------------------- */
static NOINLINE int32_t trigger_drum_hit(int64_t now_ms, uint8_t vel, const char* src) {
    if (vel < 1u) vel = 1u;
    if (vel > 100u) vel = 100u;

    ag_drums_msg_t msg;
    msg.seq = ++g_seq;
    msg.pad = g_pad;
    msg.vel = vel;
    msg.t_dev_ms = now_ms;

    uint32_t n = ag_encode_drums(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_DRUMS, AG_TOPIC_DRUMS_LEN, ev_buf, n) : K32_ERR_TOOBIG;

    g_hit_count++;
    g_last_vel = vel;
    g_flash_until_ms = now_ms + FLASH_DURATION_MS;

    out_len = 0u;
    put("geektar-mosaico-drum: t_ms="); put_i64(now_ms);
    put(" ev=hit pad="); put_u64(g_pad);
    put(" name="); put(ag_drum_name(g_pad));
    put(" vel="); put_u64(vel);
    put(" src="); put(src);
    put(" seq="); put_u64(msg.seq);
    put(" rc="); put_i64(rc);
    log_out();
    return rc;
}

/* Velocity from touch distance to drum center (100 at center -> 78 at rim) */
static uint8_t touch_vel_from_xy(int32_t px, int32_t py) {
    int32_t dx = px - DRUM_CX;
    int32_t dy = py - DRUM_CY;
    int32_t d2 = dx * dx + dy * dy;
    if (d2 <= 60 * 60) return 100u;
    if (d2 >= 180 * 180) return 78u;
    float d = fast_sqrtf((float)d2);
    int32_t v = 100 - (int32_t)(((d - 60.0f) * 22.0f) / 120.0f);
    if (v < 78) v = 78;
    if (v > 100) v = 100;
    return (uint8_t)v;
}

/* ---- 100 Hz 5-point multi-touch drum head + HUD controls ------------- */
static NOINLINE void poll_touch(int64_t now_ms) {
    if (!g_touch_ok) return;
    int32_t n = k32_touch_read(g_pts, MAX_FINGERS);
    if (n < 0) return;
    uint32_t cnt = (uint32_t)n;
    if (cnt > MAX_FINGERS) cnt = MAX_FINGERS;
    g_touch_count = cnt;

    uint8_t pad_touched = 0u;
    uint8_t imu_touched = 0u;
    uint8_t matched_slot[MAX_FINGERS];
    for (uint32_t i = 0u; i < MAX_FINGERS; i++) matched_slot[i] = 0u;

    for (uint32_t i = 0u; i < cnt; i++) {
        int32_t px = g_pts[i].x;
        int32_t py = g_pts[i].y;

        /* Top HUD buttons */
        if (py < HUD_H) {
            if (px < 280) pad_touched = 1u;
            else          imu_touched = 1u;
            continue;
        }

        /* Drum head multi-finger tracking */
        int32_t best_slot = -1;
        int32_t best_dist = TOUCH_MATCH_DIST + 1;
        for (uint32_t s = 0u; s < MAX_FINGERS; s++) {
            if (!g_fingers[s].active || matched_slot[s]) continue;
            int32_t dx = px - g_fingers[s].x; if (dx < 0) dx = -dx;
            int32_t dy = py - g_fingers[s].y; if (dy < 0) dy = -dy;
            int32_t md = dx + dy;
            if (md < best_dist) {
                best_dist = md;
                best_slot = (int32_t)s;
            }
        }

        if (best_slot >= 0) {
            /* Existing finger still held down — update position, don't re-fire */
            g_fingers[best_slot].x = px;
            g_fingers[best_slot].y = py;
            matched_slot[best_slot] = 1u;
        } else {
            /* New finger landing! Check local bounce debounce on nearby inactive slot */
            int32_t free_slot = -1;
            int bounce = 0;
            for (uint32_t s = 0u; s < MAX_FINGERS; s++) {
                if (!g_fingers[s].active && !matched_slot[s]) {
                    int32_t dx = px - g_fingers[s].x; if (dx < 0) dx = -dx;
                    int32_t dy = py - g_fingers[s].y; if (dy < 0) dy = -dy;
                    if ((dx + dy) <= TOUCH_MATCH_DIST &&
                        (now_ms - g_fingers[s].last_fire_ms) < TOUCH_DEBOUNCE_MS) {
                        bounce = 1;
                        free_slot = (int32_t)s;
                        break;
                    }
                    if (free_slot < 0) free_slot = (int32_t)s;
                }
            }
            if (free_slot >= 0) {
                g_fingers[free_slot].active = 1u;
                g_fingers[free_slot].x = px;
                g_fingers[free_slot].y = py;
                matched_slot[free_slot] = 1u;
                if (!bounce) {
                    g_fingers[free_slot].last_fire_ms = now_ms;
                    g_last_touch_hit_ms = now_ms;
                    uint8_t vel = touch_vel_from_xy(px, py);
                    (void)trigger_drum_hit(now_ms, vel, "touch");
                }
            }
        }
    }

    /* Mark lifted fingers inactive (keeping last x/y/fire_ms for bounce guard) */
    for (uint32_t s = 0u; s < MAX_FINGERS; s++) {
        if (!matched_slot[s]) g_fingers[s].active = 0u;
    }

    /* Debounced HUD PAD cycle tap */
    if (pad_touched) {
        if (!g_pad_tap_latched) {
            g_pad_tap_latched = 1u;
            set_active_pad((uint8_t)((g_pad + 1u) % AG_DRUM_NUM_PADS));
            out_len = 0u;
            put("geektar-mosaico-drum: t_ms="); put_i64(now_ms);
            put(" ev=config pad="); put_u64(g_pad);
            put(" name="); put(ag_drum_name(g_pad));
            put(" src=touch_hud");
            log_out();
        }
    } else {
        g_pad_tap_latched = 0u;
    }

    /* Debounced HUD IMU toggle tap */
    if (imu_touched) {
        if (!g_imu_tap_latched) {
            g_imu_tap_latched = 1u;
            g_imu_enabled = g_imu_enabled ? 0u : 1u;
            g_imu_has_prev = 0u;
            out_len = 0u;
            put("geektar-mosaico-drum: t_ms="); put_i64(now_ms);
            put(" ev=config imu="); put_u64(g_imu_enabled);
            put(" src=touch_hud");
            log_out();
        }
    } else {
        g_imu_tap_latched = 0u;
    }
}

/* ---- 100 Hz BMI270 physical knock / stomp trigger -------------------- */
static NOINLINE void poll_imu(int64_t now_ms) {
    if (!g_imu.ready || !g_imu_enabled) return;
    float ax, ay, az, gx, gy, gz;
    if (bmi270_wasm_read(&g_imu, &ax, &ay, &az, &gx, &gy, &gz) != 0) return;

    if (!g_imu_has_prev) {
        g_prev_ax = ax; g_prev_ay = ay; g_prev_az = az;
        g_imu_has_prev = 1u;
        return;
    }

    float dax = ax - g_prev_ax;
    float day = ay - g_prev_ay;
    float daz = az - g_prev_az;
    g_prev_ax = ax; g_prev_ay = ay; g_prev_az = az;

    float da2 = dax * dax + day * day + daz * daz;
    float thr2 = g_imu_thresh_ms2 * g_imu_thresh_ms2;
    if (da2 > thr2) {
        float da = fast_sqrtf(da2);
        if (da > g_imu_peak_da) g_imu_peak_da = da;
        /* Refractory debounce + suppress right after a touch hit so screen taps don't double-fire */
        if ((now_ms - g_last_imu_fire_ms) >= IMU_REFRACT_MS &&
            (now_ms - g_last_touch_hit_ms) >= IMU_REFRACT_MS) {
            g_last_imu_fire_ms = now_ms;
            /* Scale velocity 65..100 from threshold..24 m/s^2 */
            float span = 24.0f - g_imu_thresh_ms2;
            if (span < 4.0f) span = 4.0f;
            float frac = (da - g_imu_thresh_ms2) / span;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            uint8_t vel = (uint8_t)(65 + (int32_t)(frac * 35.0f + 0.5f));
            (void)trigger_drum_hit(now_ms, vel, "imu");
        }
    }
}

/* ---- HTTP helpers & status responder --------------------------------- */
static int path_eq(const char* p, uint32_t n, const char* lit) {
    uint32_t m = slen(lit);
    if (n != m) return 0;
    for (uint32_t i = 0u; i < n; i++) if (p[i] != lit[i]) return 0;
    return 1;
}

static int path_starts_with(const char* p, uint32_t n, const char* prefix) {
    uint32_t m = slen(prefix);
    if (n < m) return 0;
    for (uint32_t i = 0u; i < m; i++) if (p[i] != prefix[i]) return 0;
    return 1;
}

static int query_get_str(const char* q, const char* qend, const char* key, const char** out_val, uint32_t* out_len) {
    uint32_t klen = slen(key);
    const char* p = q;
    while (p < qend) {
        const char* amp = p;
        while (amp < qend && *amp != '&') amp++;
        if ((uint32_t)(amp - p) > klen && p[klen] == '=') {
            uint32_t j = 0u;
            while (j < klen && p[j] == key[j]) j++;
            if (j == klen) {
                *out_val = p + klen + 1u;
                *out_len = (uint32_t)(amp - (p + klen + 1u));
                return 1;
            }
        }
        p = (amp < qend) ? amp + 1 : qend;
    }
    return 0;
}

static int query_get_i32(const char* q, const char* qend, const char* key, int32_t* out) {
    const char* v = 0;
    uint32_t vlen = 0u;
    if (!query_get_str(q, qend, key, &v, &vlen) || vlen == 0u) return 0;
    uint32_t i = 0u;
    int neg = 0;
    if (v[0] == '-') { neg = 1; i = 1u; }
    if (i >= vlen || v[i] < '0' || v[i] > '9') return 0;
    int32_t acc = 0;
    while (i < vlen && v[i] >= '0' && v[i] <= '9') {
        acc = acc * 10 + (v[i] - '0');
        i++;
    }
    *out = neg ? -acc : acc;
    return 1;
}

static NOINLINE void build_status_json(int64_t now_ms) {
    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"geektar-mosaico-drum\"");
    put(",\"pad\":"); put_u64(g_pad);
    put(",\"name\":\""); put(ag_drum_name(g_pad)); put("\"");
    put(",\"hits\":"); put_u64(g_hit_count);
    put(",\"last_vel\":"); put_u64(g_last_vel);
    put(",\"seq\":"); put_u64(g_seq);
    put(",\"imu_ok\":"); put(g_imu.ready ? "true" : "false");
    put(",\"imu_enabled\":"); put(g_imu_enabled ? "true" : "false");
    put(",\"imu_thresh_x10\":"); put_i64((int64_t)(g_imu_thresh_ms2 * 10.0f + 0.5f));
    put(",\"imu_peak_x10\":"); put_i64((int64_t)(g_imu_peak_da * 10.0f + 0.5f));
    put(",\"touches\":"); put_u64(g_touch_count);
    put(",\"disp_ok\":"); put(g_disp_ok ? "true" : "false");
    put(",\"touch_ok\":"); put(g_touch_ok ? "true" : "false");
    put(",\"t_ms\":"); put_i64(now_ms);
    put("}\n");
}

/* ---- Guest exports --------------------------------------------------- */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(req_buf) ? (uint32_t)(uintptr_t)req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    int64_t now_ms = k32_time_ms();

    /* Parse DRUM_PAD env var (default kick) */
    char pbuf[24];
    int32_t pn = k32_env_get("DRUM_PAD", 8u, pbuf, sizeof(pbuf) - 1u);
    uint8_t pad = AG_DRUM_KICK;
    if (pn > 0) (void)parse_pad_spec(pbuf, (uint32_t)pn, &pad);
    set_active_pad(pad);

    g_imu_enabled = env_int("IMU_EN", 1) ? 1u : 0u;
    int32_t thr_x10 = env_int("IMU_THRESH_X10", 85);
    if (thr_x10 < 20) thr_x10 = 20;
    if (thr_x10 > 350) thr_x10 = 350;
    g_imu_thresh_ms2 = (float)thr_x10 * 0.1f;

    for (uint32_t i = 0u; i < MAX_FINGERS; i++) {
        g_fingers[i].active = 0u;
        g_fingers[i].x = -1000;
        g_fingers[i].y = -1000;
        g_fingers[i].last_fire_ms = -1000;
    }

    int32_t fmt = 0;
    if (k32_display_info(&g_disp_w, &g_disp_h, &fmt) == 0 && g_disp_w > 0 && g_disp_h > 0) {
        g_disp_ok = 1;
    } else {
        g_disp_w = DISP_W_DEFAULT;
        g_disp_h = DISP_H_DEFAULT;
        g_disp_ok = 0;
    }

    k32_touch_point_t dummy[1];
    g_touch_ok = (k32_touch_read(dummy, 1u) >= 0) ? 1 : 0;

    int32_t irc = bmi270_wasm_init(&g_imu, BMI270_DEFAULT_BUS, BMI270_DEFAULT_ADDR);

    out_len = 0u;
    put("geektar-mosaico-drum: init t_ms="); put_i64(now_ms);
    put(" pad="); put_u64(g_pad);
    put(" name="); put(ag_drum_name(g_pad));
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" touch_ok="); put_u64((uint32_t)g_touch_ok);
    put(" imu_ok="); put_u64(g_imu.ready);
    put(" imu_rc="); put_i64(irc);
    put(" seq_base="); put_u64(g_seq);
    log_out();

    if (g_disp_ok) {
        draw_full_screen();
    }
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    poll_touch(now_ms);
    poll_imu(now_ms);
    update_display(now_ms);
    /* Return 1 for 10 ms (100 Hz) drum touch & knock responsiveness */
    return 1;
}

K32_EXPORT("k32_handle") int32_t k32_handle(uint32_t ptr, uint32_t len) {
    const char* r = (const char*)(uintptr_t)ptr;
    const char* end = r + len;
    const char* sp1 = r;
    while (sp1 < end && *sp1 != ' ') sp1++;
    const char* uri = (sp1 < end) ? sp1 + 1 : end;
    const char* uri_end = uri;
    while (uri_end < end && *uri_end != ' ' && *uri_end != '\n' && *uri_end != '\r') uri_end++;
    const char* qmark = uri;
    while (qmark < uri_end && *qmark != '?') qmark++;
    uint32_t path_len = (uint32_t)(qmark - uri);
    const char* q = (qmark < uri_end) ? qmark + 1 : uri_end;

    const char* path = uri;
    if (path_starts_with(path, path_len, "/geektar/drum")) {
        path += 13u; path_len -= 13u;
    } else if (path_starts_with(path, path_len, "/drum")) {
        path += 5u; path_len -= 5u;
    }
    if (path_len == 0u) { path = "/"; path_len = 1u; }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/hit")) {
        int32_t vel = 100;
        (void)query_get_i32(q, uri_end, "vel", &vel);
        if (vel < 1) vel = 1;
        if (vel > 100) vel = 100;
        const char* ps = 0; uint32_t plen = 0u;
        uint8_t new_pad = g_pad;
        if (query_get_str(q, uri_end, "pad", &ps, &plen) && parse_pad_spec(ps, plen, &new_pad)) {
            set_active_pad(new_pad);
        }
        (void)trigger_drum_hit(now_ms, (uint8_t)vel, "http");
        build_status_json(now_ms);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/config")) {
        const char* ps = 0; uint32_t plen = 0u;
        uint8_t new_pad = g_pad;
        if (query_get_str(q, uri_end, "pad", &ps, &plen) && parse_pad_spec(ps, plen, &new_pad)) {
            set_active_pad(new_pad);
        }
        int32_t v = 0;
        if (query_get_i32(q, uri_end, "imu", &v)) {
            g_imu_enabled = v ? 1u : 0u;
            g_imu_has_prev = 0u;
        }
        if (query_get_i32(q, uri_end, "thresh", &v)) {
            if (v < 20) v = 20;
            if (v > 350) v = 350;
            g_imu_thresh_ms2 = (float)v * 0.1f;
        }
        out_len = 0u;
        put("geektar-mosaico-drum: t_ms="); put_i64(now_ms);
        put(" ev=config pad="); put_u64(g_pad);
        put(" name="); put(ag_drum_name(g_pad));
        put(" imu="); put_u64(g_imu_enabled);
        put(" src=http");
        log_out();
        build_status_json(now_ms);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/") || path_eq(path, path_len, "/status")) {
        build_status_json(now_ms);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    out_len = 0u;
    put("{\"ok\":false,\"error\":\"GET /status, POST /hit?vel=100, POST /config?pad=kick&imu=1\"}\n");
    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write(out_buf, out_len);
    k32_resp_end();
    return 404;
}
