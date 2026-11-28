/*
 * airguitar-neck: ESP-Mosaico (ESP32-S31) kube32 Wasm instrument pod.
 *
 * Features:
 *   - 480x480 AMOLED guitar fretboard UI with 6 horizontal strings (E2..E4)
 *     aligned parallel to the device's local X axis, graduated string thickness,
 *     touch markers, strum flash animation, big scaled HUD readouts (FRET, X mm),
 *     live bi-directional X-position rail cursor, and real-time a_lin_x meter.
 *   - 5-point capacitive touch driver (k32_touch_read) mapping up to 5
 *     simultaneous touches to the 6-bit pressed string bitmask (bits 0..5),
 *     plus tap-to-zero on the top-left HUD pill.
 *   - Rotation-adjusted device-local X-axis neck tracking using onboard BMI270
 *     IMU over I2C0 (0x69) + translation-gated Mahony 6-DOF quaternion gravity
 *     subtraction + ZUPT + 1-Euro filter + 65%/35% Schmitt-trigger hysteresis
 *     + 40 ms lookback ring buffer.
 *   - Event bus (airguitar_proto.h):
 *       Subscribes: airguitar.control, airguitar.strum
 *       Publishes:  airguitar.state,   airguitar.play
 *   - HTTP inspection & simulator E2E endpoints (port 7000; accepts direct /status
 *     as well as Ingress-prefixed /neck/status and /airguitar/neck/status):
 *       GET  / or /status
 *       POST /calibrate   (?action=reset to uncalibrate)
 *       POST /sim         (?x_mm=..&fret=..&strings=..&cal=..&clear=1
 *                          or ?imu=1&ax=..&ay=..&az=..&gx=..&gy=..&gz=..&dt_ms=..&steps=..&align=1)
 *
 * Capabilities / resources:
 *   - hardware.kube32.io/tft-display: "1"  (DISPLAY)
 *   - hardware.kube32.io/touch: "1"        (TOUCH)
 *   - hardware.kube32.io/ipc: "1"          (CHANNEL_IPC)
 *   - esp32.io/i2c-bus-0: "1"              (onboard BMI270 at 0x69 on I2C0)
 */
#include "k32_app_abi.h"
#include "../common/airguitar_proto.h"
#include "bmi270_wasm.h"
#include "neck_tracker.h"

#define NOINLINE __attribute__((noinline))

/* ---- Display layout (480x480 AMOLED, RGB565) ------------------------- */
#define DISP_W_DEFAULT       480
#define DISP_H_DEFAULT       480
#define HUD_H                108
#define LANE_H               62   /* 6 * 62 = 372 -> 108 + 372 = 480 */
#define STRING_STRIP_HALF_H  15   /* 30 px dirty band per string */

/* Live neck rail geometry (y=44..74, 30 px tall, centered at x=240) */
#define RAIL_X0              12
#define RAIL_W               456
#define RAIL_Y0              44
#define RAIL_H               30
#define RAIL_RANGE_MM        300  /* full-scale +/-300 mm across rail (12 frets each way) */

/* Live a_lin_x accelerometer bar geometry (y=82..98, centered at x=126) */
#define AMETER_X0            12
#define AMETER_W             228
#define AMETER_Y0            82
#define AMETER_H             16

/* RGB565 palette */
#define C_BG_HUD             0x10A2u  /* deep charcoal */
#define C_HUD_DIVIDER        0x39E7u  /* slate line */
#define C_RAIL_BG            0x18E3u  /* dark gunmetal */
#define C_RAIL_BORDER        0x4A69u
#define C_BOARD_BG           0x20C2u  /* dark rosewood */
#define C_BOARD_ALT          0x2903u  /* subtle lane tint */
#define C_FRET_WIRE          0x4A69u  /* brushed nickel */
#define C_NUT                0xDEFBu  /* ivory nut */
#define C_INLAY              0x6B4Du  /* mother-of-pearl dot */
#define C_WHITE              0xFFFFu
#define C_GRAY               0x9CD3u
#define C_DIM                0x5AEBu
#define C_AMBER              0xFD20u  /* WAIT FOR REF */
#define C_AMBER_BG           0x6200u
#define C_GREEN              0x07E8u  /* LIVE */
#define C_GREEN_BG           0x0320u
#define C_CYAN               0x07FFu  /* active position cursor */
#define C_CYAN_DIM           0x03EFu  /* position trail */
#define C_GOLD               0xFFE0u  /* strum flash */
#define C_MAGENTA            0xF81Fu  /* a_lin_x bar / touch marker */
#define C_TOUCH_CORE         0xFFFFu

/* Unpressed string metallic shades (warm bronze wound -> bright steel plain) */
static const uint16_t kStringIdleColor[AG_NUM_STRINGS] = {
    0xC4A5u,  /* E2 wound bronze */
    0xCCEAu,  /* A2 */
    0xD52Eu,  /* D3 */
    0xB596u,  /* G3 steel */
    0xCE59u,  /* B3 */
    0xDEFBu   /* E4 high steel */
};

/* Pressed string glow colors (distinct per string for easy visual feedback) */
static const uint16_t kStringHotColor[AG_NUM_STRINGS] = {
    0xF9A6u,  /* E2 coral red */
    0xFCA0u,  /* A2 orange */
    0xFFE0u,  /* D3 yellow */
    0x07ECu,  /* G3 emerald */
    0x07FFu,  /* B3 cyan */
    0xB81Fu   /* E4 violet */
};

static const int32_t kStringThickness[AG_NUM_STRINGS] = { 7, 6, 5, 4, 3, 2 };
static const int32_t kFretWireX[5] = { 16, 128, 240, 352, 464 };

/* ---- Pod buffers & state --------------------------------------------- */
static uint8_t req_buf[1024];
static char out_buf[1152];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
/* Scratch RGB565 buffer for single-call k32_display_blit of big HUD text (max 96x20 px) */
static uint16_t g_blit_buf[96u * 20u];

static bmi270_wasm_t g_imu;
static neck_tracker_t g_nt;

static int32_t g_disp_w = DISP_W_DEFAULT;
static int32_t g_disp_h = DISP_H_DEFAULT;
static int32_t g_disp_ok = 0;
static int32_t g_touch_ok = 0;

/* Touch & string state */
static uint8_t g_strings_mask = 0u;
static uint8_t g_sim_touch_override = 0u;
static uint8_t g_sim_strings_mask = 0u;
static uint32_t g_touch_count = 0u;
static int32_t g_touch_x[AG_NUM_STRINGS];  /* -1 if not touched on screen */
static k32_touch_point_t g_last_pts[5];
static uint8_t g_hud_tap_latched = 0u;     /* debounce for top-left HUD zero tap */

/* Telemetry, strum, and UI dirty tracking */
static uint32_t g_state_seq = 0u;
static uint32_t g_play_count = 0u;
static uint32_t g_ctrl_count = 0u;
static uint32_t g_last_strum_seq = 0u;
static int64_t g_last_tick_ms = 0;
static int64_t g_last_state_emit_ms = 0;
static int64_t g_last_hud_draw_ms = 0;
static int64_t g_flash_until_ms = 0;
static uint8_t g_flash_mask = 0u;
static uint8_t g_pluck_flash_mask = 0u;

/* Previous rendered UI values for dirty-region diffing */
static uint8_t g_ui_inited = 0u;
static uint8_t g_ui_cal = 0xFFu;
static uint8_t g_ui_fret = 0xFFu;
static int32_t g_ui_xmm = -99999;
static int32_t g_ui_rail_xmm = -99999;
static int32_t g_ui_alin_px = -99999;
static uint8_t g_ui_mask = 0xFFu;
static uint8_t g_ui_pill_mask = 0xFFu;
static uint8_t g_ui_flash_mask = 0xFFu;
static uint8_t g_ui_div_flash = 0xFFu;
static int32_t g_ui_touch_x[AG_NUM_STRINGS];

/* ---- Freestanding string / number formatting ------------------------- */
static uint32_t slen(const char* s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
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

static void put_hex2(uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    put("0x");
    put_ch(hex[(v >> 4) & 0x0Fu]);
    put_ch(hex[v & 0x0Fu]);
}

/* Format float with 2 decimal places */
static void put_f2(float v) {
    int32_t scaled = (int32_t)(v * 100.0f + (v >= 0.0f ? 0.5f : -0.5f));
    if (scaled < 0) {
        put_ch('-');
        scaled = -scaled;
    }
    put_u64((uint64_t)(scaled / 100));
    put_ch('.');
    int32_t frac = scaled % 100;
    put_ch((char)('0' + (frac / 10)));
    put_ch((char)('0' + (frac % 10)));
}

static void log_out(void) {
    if (out_len > 0u) k32_log(out_buf, out_len);
}

static int32_t env_int(const char* key, int32_t def) {
    char b[16];
    int32_t n = k32_env_get(key, slen(key), b, sizeof(b) - 1u);
    if (n <= 0) return def;
    int32_t i = 0, neg = 0, v = 0;
    if (b[0] == '-') { neg = 1; i = 1; }
    if (i >= n) return def;
    int32_t base = 10;
    if (!neg && n > 2 && b[0] == '0' && (b[1] == 'x' || b[1] == 'X')) {
        base = 16;
        i = 2;
    }
    for (; i < n; i++) {
        char c = b[i];
        int32_t d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return def;
        v = v * base + d;
    }
    return neg ? -v : v;
}

/* ---- Compact 3x5 scaled block font for high-visibility AMOLED HUD ---- */
/* Each glyph is 5 rows of 3 bits (MSB=left col, 0..7) -> crisp at 2x..4x! */
static uint16_t big_glyph_bits(char c) {
    switch (c) {
        case '0': return 0x7B6Fu; /* 111 101 101 101 111 */
        case '1': return 0x2492u; /* 010 010 010 010 010 */
        case '2': return 0x73E7u; /* 111 001 111 100 111 */
        case '3': return 0x739Fu; /* 111 001 111 001 111 */
        case '4': return 0x5BC9u; /* 101 101 111 001 001 */
        case '5': return 0x79CFu; /* 111 100 111 001 111 */
        case '6': return 0x79EFu; /* 111 100 111 101 111 */
        case '7': return 0x7249u; /* 111 001 001 001 001 */
        case '8': return 0x7BEFu; /* 111 101 111 101 111 */
        case '9': return 0x7BCFu; /* 111 101 111 001 111 */
        case '+': return 0x04E4u; /* 000 010 111 010 000 */
        case '-': return 0x00E0u; /* 000 000 111 000 000 */
        case 'F': return 0x79E4u; /* 111 100 111 100 100 */
        case 'R': return 0x7BEAu; /* 111 101 111 110 101 */
        case 'E': return 0x79E7u; /* 111 100 111 100 111 */
        case 'T': return 0x7492u; /* 111 010 010 010 010 */
        case 'X': return 0x5AA5u; /* 101 101 010 101 101 */
        case 'L': return 0x4927u; /* 100 100 100 100 111 */
        case 'I': return 0x7497u; /* 111 010 010 010 111 */
        case 'V': return 0x5B6Au; /* 101 101 101 101 010 */
        case 'W': return 0x5B7Fu; /* 101 101 101 111 111 */
        case 'A': return 0x7BEAu; /* 111 101 111 101 101 */
        case 'O': return 0x7B6Fu;
        case 'K': return 0x5AEAu; /* 101 101 110 101 101 */
        case 'M': return 0x7F6Du; /* 111 111 101 101 101 */
        default:  return 0x0000u;
    }
}

/* Render a 3x5 scaled string into g_blit_buf and flush in ONE k32_display_blit
 * call (replaces 35-65 separate blocking QSPI k32_display_rect calls!). */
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

/* ---- Display rendering (480x480 AMOLED, dirty-region updates) -------- */
/* Inverted Y string order matching guitar tab / web fretboard UI:
 * top lane 0 = string 5 (E4, high e, thin), bottom lane 5 = string 0 (E2, low E, thick). */
static uint32_t string_lane(uint32_t idx) {
    return (AG_NUM_STRINGS - 1u) - idx;
}

static int32_t string_y_center(uint32_t idx) {
    return HUD_H + (LANE_H / 2) + (int32_t)string_lane(idx) * LANE_H;
}

static NOINLINE void draw_string_strip(uint32_t idx, uint8_t pressed, uint8_t flashing, int32_t tx) {
    if (!g_disp_ok || idx >= AG_NUM_STRINGS) return;
    uint32_t lane = string_lane(idx);
    int32_t yc = string_y_center(idx);
    int32_t y0 = yc - STRING_STRIP_HALF_H;
    int32_t h  = STRING_STRIP_HALF_H * 2;
    uint16_t bg = (lane & 1u) ? C_BOARD_ALT : C_BOARD_BG;

    (void)k32_display_rect(0, y0, g_disp_w, h, bg);
    (void)k32_display_rect(kFretWireX[0], y0, 4, h, C_NUT);
    for (uint32_t w = 1u; w < 5u; w++) {
        (void)k32_display_rect(kFretWireX[w], y0, 2, h, C_FRET_WIRE);
    }
    if (idx == 2u || idx == 3u) {
        (void)k32_display_rect(290, yc - 4, 8, 8, C_INLAY);
    }

    int32_t thick = kStringThickness[idx];
    uint16_t col = kStringIdleColor[idx];
    if (flashing) {
        col = C_GOLD;
        thick += 4;
    } else if (pressed) {
        col = kStringHotColor[idx];
        thick += 2;
    }
    (void)k32_display_rect(24, yc - (thick / 2), g_disp_w - 24, thick, col);

    const char* sname = ag_string_name(idx);
    uint16_t lfg = flashing ? C_GOLD : (pressed ? kStringHotColor[idx] : C_GRAY);
    (void)k32_display_text(2, yc - 4, sname, 2u, lfg, bg);

    if (pressed && tx >= 26 && tx < g_disp_w - 12) {
        (void)k32_display_rect(tx - 10, yc - 10, 20, 20, C_MAGENTA);
        (void)k32_display_rect(tx - 5,  yc - 5,  10, 10, C_TOUCH_CORE);
    }
}

/* Draw the high-visibility bi-directional neck X-position rail (y=44..74).
 * Kept to 4-5 tiny QSPI rects (~1.5 ms) so k32_tick never holds call_mutex > 4 ms. */
static NOINLINE void draw_neck_rail(int32_t xmm, uint8_t calibrated, uint8_t draw_border) {
    int32_t cx = RAIL_X0 + RAIL_W / 2;
    if (draw_border) {
        uint16_t border = calibrated ? C_RAIL_BORDER : C_AMBER;
        (void)k32_display_rect(RAIL_X0, RAIL_Y0, RAIL_W, RAIL_H, border);
    }
    /* Clear inner track */
    (void)k32_display_rect(RAIL_X0 + 2, RAIL_Y0 + 2, RAIL_W - 4, RAIL_H - 4, C_RAIL_BG);
    /* Center 0 mm reference line */
    (void)k32_display_rect(cx - 1, RAIL_Y0 + 2, 3, RAIL_H - 4, C_WHITE);

    if (!calibrated) {
        (void)k32_display_text(RAIL_X0 + 116, RAIL_Y0 + 11, "CLICK ATOM OR TAP TOP-LEFT TO ZERO", 34u, C_AMBER, C_RAIL_BG);
        return;
    }

    int32_t clamped = xmm;
    if (clamped < -RAIL_RANGE_MM) clamped = -RAIL_RANGE_MM;
    if (clamped >  RAIL_RANGE_MM) clamped =  RAIL_RANGE_MM;
    int32_t half_span = (RAIL_W / 2) - 14;
    int32_t cur_x = cx + (clamped * half_span) / RAIL_RANGE_MM;

    if (cur_x > cx + 2) {
        (void)k32_display_rect(cx + 2, RAIL_Y0 + 8, cur_x - cx - 2, RAIL_H - 16, C_CYAN_DIM);
    } else if (cur_x < cx - 1) {
        (void)k32_display_rect(cur_x, RAIL_Y0 + 8, cx - cur_x - 1, RAIL_H - 16, C_CYAN_DIM);
    }
    (void)k32_display_rect(cur_x - 9, RAIL_Y0 + 3, 18, RAIL_H - 6, C_CYAN);
}

/* Draw live center-zero gravity-subtracted a_lin_x meter (y=82..98) */
static NOINLINE void draw_alin_meter(int32_t px_offset) {
    int32_t cx = AMETER_X0 + AMETER_W / 2;
    (void)k32_display_rect(AMETER_X0, AMETER_Y0, AMETER_W, AMETER_H, C_RAIL_BG);
    (void)k32_display_rect(cx - 1, AMETER_Y0 + 1, 2, AMETER_H - 2, C_GRAY);

    if (px_offset > 1) {
        (void)k32_display_rect(cx + 1, AMETER_Y0 + 3, px_offset, AMETER_H - 6, C_GREEN);
    } else if (px_offset < -1) {
        int32_t w = -px_offset;
        (void)k32_display_rect(cx - 1 - w, AMETER_Y0 + 3, w, AMETER_H - 6, C_MAGENTA);
    }
}

/* Draw ONLY the changed string indicator pills (bottom-right of HUD, y=80..100) */
static NOINLINE void draw_string_pills(uint8_t mask, uint8_t force) {
    uint8_t diff = force ? AG_ALL_STRINGS_MASK : (uint8_t)((mask ^ g_ui_pill_mask) & AG_ALL_STRINGS_MASK);
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        if (!(diff & (1u << i))) continue;
        int32_t px = 256 + (int32_t)i * 36;
        uint8_t on = (mask & (1u << i)) ? 1u : 0u;
        uint16_t bg = on ? kStringHotColor[i] : 0x2104u;
        uint16_t fg = on ? 0x0000u : C_GRAY;
        (void)k32_display_rect(px, 80, 32, 20, bg);
        const char* sn = ag_string_name(i);
        (void)k32_display_text(px + 10, 86, sn, 2u, fg, bg);
    }
    g_ui_pill_mask = mask;
}

/* Update HUD: when force=1 draw full HUD (boot); when force=0 draw AT MOST ONE
 * dirty HUD widget per k32_tick so call_mutex is never held > ~3-4 ms! */
static NOINLINE int draw_hud_step(uint8_t force) {
    if (!g_disp_ok) return 0;
    int32_t xmm = (int32_t)(g_nt.x_filt_mm + (g_nt.x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    int32_t half_am = (AMETER_W / 2) - 4;
    float al = nt_clampf(g_nt.a_lin_x, -6.0f, 6.0f);
    int32_t alin_px = (int32_t)((al / 6.0f) * (float)half_am);

    int32_t dx_mm = xmm - g_ui_xmm;
    if (dx_mm < 0) dx_mm = -dx_mm;
    int32_t dr_mm = xmm - g_ui_rail_xmm;
    if (dr_mm < 0) dr_mm = -dr_mm;
    int32_t da_px = alin_px - g_ui_alin_px;
    if (da_px < 0) da_px = -da_px;

    if (force) {
        (void)k32_display_rect(0, 0, g_disp_w, HUD_H - 2, C_BG_HUD);
        (void)k32_display_rect(0, HUD_H - 2, g_disp_w, 2, C_HUD_DIVIDER);
        g_ui_div_flash = 0u;
    }

    /* 1. Top-left tappable status pill (2 QSPI calls) */
    if (force || g_ui_cal != g_nt.calibrated) {
        uint16_t pbg = g_nt.calibrated ? C_GREEN_BG : C_AMBER_BG;
        uint16_t pfg = g_nt.calibrated ? C_GREEN : C_AMBER;
        (void)k32_display_rect(8, 6, 154, 30, pbg);
        if (g_nt.calibrated) draw_big_str(44, 13, "LIVE OK", 3, pfg, pbg);
        else                 draw_big_str(38, 13, "WAIT REF", 3, pfg, pbg);
        g_ui_cal = g_nt.calibrated;
        /* Invalidate fret & rail color on cal change */
        g_ui_fret = 0xFFu;
        g_ui_rail_xmm = -99999;
        if (!force) return 1;
    }

    /* 2. Top-center GIANT 4x FRET display (1 blit!) */
    if (force || g_ui_fret != g_nt.fret) {
        char fstr[5];
        fstr[0] = 'F';
        fstr[1] = ' ';
        fstr[2] = (char)('0' + (g_nt.fret / 10u));
        fstr[3] = (char)('0' + (g_nt.fret % 10u));
        fstr[4] = '\0';
        uint16_t fcol = g_nt.calibrated ? C_CYAN : C_AMBER;
        draw_big_str(182, 8, fstr, 4, fcol, C_BG_HUD);
        g_ui_fret = g_nt.fret;
        if (!force) return 1;
    }

    /* 3. Bottom-right changed string pills (2 calls per changed bit) */
    if (force || g_ui_pill_mask != g_strings_mask) {
        draw_string_pills(g_strings_mask, force);
        if (!force) return 1;
    }

    /* 4. Top-right bold 3x signed X mm readout (1 blit!) */
    if (force || dx_mm >= 5) {
        char xstr[8];
        int32_t ax = xmm;
        xstr[0] = 'X';
        if (ax < 0) { xstr[1] = '-'; ax = -ax; }
        else xstr[1] = '+';
        if (ax > 999) ax = 999;
        xstr[2] = (char)('0' + ((ax / 100) % 10));
        xstr[3] = (char)('0' + ((ax / 10) % 10));
        xstr[4] = (char)('0' + (ax % 10));
        xstr[5] = 'M';
        xstr[6] = 'M';
        xstr[7] = '\0';
        draw_big_str(332, 11, xstr, 3, C_WHITE, C_BG_HUD);
        g_ui_xmm = xmm;
        if (!force) return 1;
    }

    /* 5. Middle bi-directional X position rail (4-5 tiny rects) */
    if (force || g_ui_rail_xmm == -99999 || dr_mm >= 5) {
        uint8_t border = (force || g_ui_rail_xmm == -99999) ? 1u : 0u;
        draw_neck_rail(xmm, g_nt.calibrated, border);
        g_ui_rail_xmm = xmm;
        if (!force) return 1;
    }

    /* 6. Bottom-left live a_lin_x motion meter (3 tiny rects) */
    if (force || da_px >= 6) {
        draw_alin_meter(alin_px);
        g_ui_alin_px = alin_px;
        if (!force) return 1;
    }

    return 0;
}

static NOINLINE void draw_full_screen(void) {
    if (!g_disp_ok) return;
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        int32_t ly0 = HUD_H + (int32_t)i * LANE_H;
        uint16_t bg = (i & 1u) ? C_BOARD_ALT : C_BOARD_BG;
        (void)k32_display_rect(0, ly0, g_disp_w, LANE_H, bg);
    }
    (void)k32_display_rect(kFretWireX[0], HUD_H, 4, g_disp_h - HUD_H, C_NUT);
    for (uint32_t w = 1u; w < 5u; w++) {
        (void)k32_display_rect(kFretWireX[w], HUD_H, 2, g_disp_h - HUD_H, C_FRET_WIRE);
    }
    (void)draw_hud_step(1u);
    uint8_t drawn_flash = 0u;
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        uint8_t pressed = (g_strings_mask & bit) ? 1u : 0u;
        uint8_t flash = ((pressed && (g_flash_mask & bit)) || (g_pluck_flash_mask & bit)) ? 1u : 0u;
        draw_string_strip(i, pressed, flash, g_touch_x[i]);
        g_ui_touch_x[i] = g_touch_x[i];
        if (flash) drawn_flash |= bit;
    }
    g_ui_mask = g_strings_mask;
    g_ui_flash_mask = drawn_flash;
    g_ui_inited = 1u;
}

/* Incremental display update: AT MOST ONE dirty strip or ONE dirty HUD widget
 * per k32_tick so call_mutex is never held > ~3-4 ms! */
static NOINLINE void update_display(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited) {
        draw_full_screen();
        g_last_hud_draw_ms = now_ms;
        return;
    }

    uint8_t active_flash = (now_ms < g_flash_until_ms) ? g_flash_mask : 0u;
    uint8_t active_pluck_flash = (now_ms < g_flash_until_ms) ? g_pluck_flash_mask : 0u;
    uint8_t div_flash = (active_flash || active_pluck_flash) ? 1u : 0u;

    /* 1. Fast 1-rect gold divider flash on strum */
    if (div_flash != g_ui_div_flash) {
        (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, div_flash ? C_GOLD : C_HUD_DIVIDER);
        g_ui_div_flash = div_flash;
        return;
    }

    /* 2. At most ONE changed fretboard string strip per tick */
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        uint8_t now_p = (g_strings_mask & bit) ? 1u : 0u;
        uint8_t old_p = (g_ui_mask & bit) ? 1u : 0u;
        uint8_t now_f = ((now_p && (active_flash & bit)) || (active_pluck_flash & bit)) ? 1u : 0u;
        uint8_t old_f = (g_ui_flash_mask & bit) ? 1u : 0u;
        int32_t dx = g_touch_x[i] - g_ui_touch_x[i];
        if (dx < 0) dx = -dx;
        if (now_p != old_p || now_f != old_f || (now_p && dx >= 16)) {
            draw_string_strip(i, now_p, now_f, g_touch_x[i]);
            g_ui_touch_x[i] = g_touch_x[i];
            if (now_p) g_ui_mask |= bit; else g_ui_mask &= (uint8_t)~bit;
            if (now_f) g_ui_flash_mask |= bit; else g_ui_flash_mask &= (uint8_t)~bit;
            return;
        }
    }

    /* 3. At most ONE dirty HUD widget (urgent cal/fret/pills immediately, else ~12 Hz) */
    if (g_ui_cal != g_nt.calibrated || g_ui_fret != g_nt.fret ||
        g_ui_pill_mask != g_strings_mask || (now_ms - g_last_hud_draw_ms) >= 80) {
        if (draw_hud_step(0u)) {
            g_last_hud_draw_ms = now_ms;
        }
    }
}

/* ---- Event emission & structured logging ----------------------------- */
static NOINLINE int32_t emit_state(int64_t now_ms) {
    ag_state_msg_t m;
    m.seq = ++g_state_seq;
    m.calibrated = g_nt.calibrated;
    m.fret = g_nt.fret;
    m.strings_mask = g_strings_mask;
    m.x_mm = (int32_t)(g_nt.x_filt_mm + (g_nt.x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    m.t_mosaico_ms = now_ms;

    uint32_t n = ag_encode_state(ev_buf, sizeof(ev_buf), &m);
    if (n == 0u) return K32_ERR_TOOBIG;
    g_last_state_emit_ms = now_ms;
    return k32_event_emit(AG_TOPIC_STATE, AG_TOPIC_STATE_LEN, ev_buf, n);
}

static NOINLINE void log_calibration(int64_t now_ms, uint32_t seq, int64_t t_atom_ms, const char* act_name) {
    out_len = 0u;
    put("airguitar-neck: calibrate t_mos="); put_i64(now_ms);
    put(" t_atom="); put_i64(t_atom_ms);
    put(" seq="); put_u64(seq);
    put(" action="); put(act_name);
    put(" cal="); put_u64(g_nt.calibrated);
    put(" g_ref="); put_f2(g_nt.g_ref);
    put(" g_body=("); put_f2(g_nt.cal_gx); put(","); put_f2(g_nt.cal_gy); put(","); put_f2(g_nt.cal_gz); put(")");
    put(" g_bias=("); put_f2(g_nt.bgx); put(","); put_f2(g_nt.bgy); put(","); put_f2(g_nt.bgz); put(")");
    log_out();
}

static NOINLINE void log_fret_change(int64_t now_ms, uint8_t old_fret, uint8_t new_fret) {
    out_len = 0u;
    put("airguitar-neck: fret t_mos="); put_i64(now_ms);
    put(" "); put_u64(old_fret); put("->"); put_u64(new_fret);
    put(" raw_fret="); put_u64(g_nt.raw_fret);
    put(" x_filt_mm="); put_f2(g_nt.x_filt_mm);
    put(" x_raw_mm="); put_f2(g_nt.x_raw_mm);
    put(" a_lin_x="); put_f2(g_nt.a_lin_x);
    put(" g_body_x="); put_f2(g_nt.gx_body);
    log_out();
}

static NOINLINE void log_touch_change(int64_t now_ms, uint8_t old_mask, uint8_t new_mask, uint32_t count) {
    char sbuf[32];
    ag_format_strings_mask(new_mask, sbuf, sizeof(sbuf));
    out_len = 0u;
    put("airguitar-neck: touch t_mos="); put_i64(now_ms);
    put(" count="); put_u64(count);
    put(" mask="); put_hex2(old_mask); put("->"); put_hex2(new_mask);
    put(" strings="); put(sbuf);
    if (count > 0u && !g_sim_touch_override) {
        put(" pts=[");
        for (uint32_t i = 0u; i < count && i < 5u; i++) {
            if (i > 0u) put(",");
            put("("); put_i64(g_last_pts[i].x); put(","); put_i64(g_last_pts[i].y); put(")");
        }
        put("]");
    }
    log_out();
}

static NOINLINE void do_calibrate(int64_t now_ms, uint32_t seq, int64_t t_atom_ms, const char* act_name) {
    nt_calibrate(&g_nt, now_ms);
    log_calibration(now_ms, seq, t_atom_ms, act_name);
    (void)emit_state(now_ms);
    /* Display refresh happens asynchronously in k32_tick (zero QSPI delay in k32_event) */
}

static NOINLINE void do_reset(int64_t now_ms, uint32_t seq, int64_t t_atom_ms) {
    nt_reset(&g_nt, now_ms);
    out_len = 0u;
    put("airguitar-neck: reset t_mos="); put_i64(now_ms);
    put(" t_atom="); put_i64(t_atom_ms);
    put(" seq="); put_u64(seq);
    put(" cal=0");
    log_out();
    (void)emit_state(now_ms);
    /* Display refresh happens asynchronously in k32_tick (zero QSPI delay in k32_event) */
}

/* ---- Touch polling (5-point CST9220 -> 6-bit string mask + HUD zero tap) ---- */
static NOINLINE void poll_touch(int64_t now_ms) {
    uint8_t new_mask = g_sim_touch_override ? g_sim_strings_mask : 0u;
    uint32_t cnt = 0u;
    uint8_t hud_zero_touched = 0u;

    if (g_touch_ok) {
        int32_t n = k32_touch_read(g_last_pts, 5u);
        if (n > 0) {
            g_sim_touch_override = 0u;
            new_mask = 0u;
            cnt = (uint32_t)n;
            if (cnt > 5u) cnt = 5u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) g_touch_x[s] = -1;
            for (uint32_t i = 0u; i < cnt; i++) {
                int32_t px = g_last_pts[i].x;
                int32_t py = g_last_pts[i].y;
                if (py < 44 && px < 176) {
                    hud_zero_touched = 1u;
                    continue;
                }
                if (py < HUD_H || py >= g_disp_h) continue;
                int32_t lane = (py - HUD_H) / LANE_H;
                if (lane < 0) lane = 0;
                if (lane >= (int32_t)AG_NUM_STRINGS) lane = (int32_t)AG_NUM_STRINGS - 1;
                int32_t s = ((int32_t)AG_NUM_STRINGS - 1) - lane;
                new_mask |= (uint8_t)(1u << s);
                g_touch_x[s] = px;
            }
        } else if (n == 0 && !g_sim_touch_override) {
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) g_touch_x[s] = -1;
        }
    }

    /* Debounced tap on top-left HUD pill calibrates / re-zeros reference */
    if (hud_zero_touched) {
        if (!g_hud_tap_latched) {
            g_hud_tap_latched = 1u;
            do_calibrate(now_ms, 0u, now_ms, "touch_hud_zero");
        }
    } else {
        g_hud_tap_latched = 0u;
    }

    if (g_sim_touch_override) {
        cnt = 0u;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (new_mask & (1u << s)) {
                cnt++;
                g_touch_x[s] = 240;
            } else {
                g_touch_x[s] = -1;
            }
        }
    }

    g_touch_count = cnt;
    if (new_mask != g_strings_mask) {
        uint8_t old_mask = g_strings_mask;
        g_strings_mask = new_mask;
        log_touch_change(now_ms, old_mask, new_mask, cnt);
        (void)emit_state(now_ms);
    }
}

/* ---- HTTP query parser & JSON status responder ----------------------- */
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

static int query_get_i32(const char* q, const char* qend, const char* key, int32_t* out) {
    uint32_t klen = slen(key);
    const char* p = q;
    while (p < qend) {
        const char* amp = p;
        while (amp < qend && *amp != '&') amp++;
        if ((uint32_t)(amp - p) > klen && p[klen] == '=') {
            uint32_t j = 0u;
            while (j < klen && p[j] == key[j]) j++;
            if (j == klen) {
                const char* v = p + klen + 1u;
                int neg = 0;
                if (v < amp && *v == '-') { neg = 1; v++; }
                else if (v < amp && *v == '+') { v++; }
                if (v >= amp || *v < '0' || *v > '9') return 0;
                int32_t acc = 0;
                while (v < amp && *v >= '0' && *v <= '9') {
                    acc = acc * 10 + (*v - '0');
                    v++;
                }
                *out = neg ? -acc : acc;
                return 1;
            }
        }
        p = (amp < qend) ? amp + 1 : qend;
    }
    return 0;
}

static int query_has_str(const char* q, const char* qend, const char* key, const char* val) {
    uint32_t klen = slen(key), vlen = slen(val);
    const char* p = q;
    while (p < qend) {
        const char* amp = p;
        while (amp < qend && *amp != '&') amp++;
        if ((uint32_t)(amp - p) == klen + 1u + vlen && p[klen] == '=') {
            uint32_t j = 0u, k = 0u;
            while (j < klen && p[j] == key[j]) j++;
            while (k < vlen && p[klen + 1u + k] == val[k]) k++;
            if (j == klen && k == vlen) return 1;
        }
        p = (amp < qend) ? amp + 1 : qend;
    }
    return 0;
}

static NOINLINE void build_status_json(int64_t now_ms) {
    char sbuf[32];
    ag_format_strings_mask(g_strings_mask, sbuf, sizeof(sbuf));
    int32_t xmm = (int32_t)(g_nt.x_filt_mm + (g_nt.x_filt_mm >= 0.0f ? 0.5f : -0.5f));
    int32_t xraw = (int32_t)(g_nt.x_raw_mm + (g_nt.x_raw_mm >= 0.0f ? 0.5f : -0.5f));
    int32_t vx_mms = (int32_t)(g_nt.vx_ms * 1000.0f);

    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"airguitar-neck\",\"calibrated\":");
    put(g_nt.calibrated ? "true" : "false");
    put(",\"fret\":"); put_u64(g_nt.fret);
    put(",\"raw_fret\":"); put_u64(g_nt.raw_fret);
    put(",\"x_mm\":"); put_i64(xmm);
    put(",\"x_raw_mm\":"); put_i64(xraw);
    put(",\"vx_mm_s\":"); put_i64(vx_mms);
    put(",\"mm_per_fret\":"); put_f2(g_nt.mm_per_fret);
    put(",\"strings_mask\":"); put_u64(g_strings_mask);
    put(",\"strings\":\""); put(sbuf); put("\"");
    put(",\"touches\":"); put_u64(g_touch_count);
    put(",\"sim_touch\":"); put(g_sim_touch_override ? "true" : "false");
    put(",\"imu_ok\":"); put(g_imu.ready ? "true" : "false");
    put(",\"imu_chip_id\":"); put_u64(g_imu.chip_id);
    put(",\"imu_samples\":"); put_u64(g_nt.imu_samples);
    put(",\"stationary\":"); put(g_nt.is_stationary ? "true" : "false");
    put(",\"a_lin_x\":"); put_f2(g_nt.a_lin_x);
    put(",\"g_ref\":"); put_f2(g_nt.g_ref);
    put(",\"g_body\":["); put_f2(g_nt.gx_body); put(","); put_f2(g_nt.gy_body); put(","); put_f2(g_nt.gz_body); put("]");
    put(",\"a_meas\":["); put_f2(g_nt.ax_meas); put(","); put_f2(g_nt.ay_meas); put(","); put_f2(g_nt.az_meas); put("]");
    put(",\"gyro\":["); put_f2(g_nt.gx_meas); put(","); put_f2(g_nt.gy_meas); put(","); put_f2(g_nt.gz_meas); put("]");
    put(",\"display\":["); put_i64(g_disp_w); put(","); put_i64(g_disp_h); put("]");
    put(",\"disp_ok\":"); put(g_disp_ok ? "true" : "false");
    put(",\"touch_ok\":"); put(g_touch_ok ? "true" : "false");
    put(",\"last_strum_seq\":"); put_u64(g_last_strum_seq);
    put(",\"play_count\":"); put_u64(g_play_count);
    put(",\"state_seq\":"); put_u64(g_state_seq);
    put(",\"ctrl_count\":"); put_u64(g_ctrl_count);
    put(",\"t_mos\":"); put_i64(now_ms);
    put("}\n");
}

/* ---- Guest exports --------------------------------------------------- */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(req_buf) ? (uint32_t)(uintptr_t)req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    int64_t now_ms = k32_time_ms();
    int32_t mm_fret = env_int("MM_PER_FRET", 25);
    int32_t neck_sign = env_int("NECK_SIGN", 1);
    uint32_t imu_bus = (uint32_t)env_int("IMU_I2C_BUS", (int32_t)BMI270_DEFAULT_BUS);
    uint8_t imu_addr = (uint8_t)env_int("IMU_I2C_ADDR", (int32_t)BMI270_DEFAULT_ADDR);

    nt_init(&g_nt, (float)mm_fret, (float)neck_sign);
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        g_touch_x[i] = -1;
        g_ui_touch_x[i] = -1;
    }

    int32_t fmt = 0;
    int32_t drc = k32_display_info(&g_disp_w, &g_disp_h, &fmt);
    if (drc == 0 && g_disp_w > 0 && g_disp_h > 0) {
        g_disp_ok = 1;
    } else {
        g_disp_w = DISP_W_DEFAULT;
        g_disp_h = DISP_H_DEFAULT;
        g_disp_ok = 0;
    }

    k32_touch_point_t dummy[1];
    int32_t trc = k32_touch_read(dummy, 1u);
    g_touch_ok = (trc >= 0) ? 1 : 0;

    int32_t irc = bmi270_wasm_init(&g_imu, imu_bus, imu_addr);

    out_len = 0u;
    put("airguitar-neck: init t_mos="); put_i64(now_ms);
    put(" disp="); put_i64(g_disp_w); put("x"); put_i64(g_disp_h);
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" touch_ok="); put_u64((uint32_t)g_touch_ok);
    put(" imu_rc="); put_i64(irc);
    put(" imu_id="); put_hex2(g_imu.chip_id);
    put(" imu_cfg="); put_u64(g_imu.config_uploaded);
    put(" mm_per_fret="); put_f2(g_nt.mm_per_fret);
    put(" neck_sign="); put_i64(neck_sign < 0 ? -1 : 1);
    log_out();

    if (g_disp_ok) {
        draw_full_screen();
        g_last_hud_draw_ms = now_ms;
    }
    g_last_tick_ms = now_ms;
    (void)emit_state(now_ms);
    return 0;
}

K32_EXPORT("k32_event") int32_t k32_event(uint32_t topic_ptr, uint32_t topic_len, uint32_t ptr, uint32_t len) {
    const char* topic = (const char*)(uintptr_t)topic_ptr;
    const char* data = (const char*)(uintptr_t)ptr;
    int64_t now_ms = k32_time_ms();

    if (ag_topic_eq(topic, topic_len, AG_TOPIC_CONTROL)) {
        ag_control_msg_t msg;
        if (!ag_decode_control(data, len, &msg)) return 0;
        g_ctrl_count++;
        if (msg.action == AG_CTRL_CALIBRATE || msg.action == AG_CTRL_RECALIBRATE) {
            do_calibrate(now_ms, msg.seq, msg.t_atom_ms, ag_ctrl_action_name(msg.action));
        } else if (msg.action == AG_CTRL_RESET) {
            do_reset(now_ms, msg.seq, msg.t_atom_ms);
        }
        return 0;
    }

    if (ag_topic_eq(topic, topic_len, AG_TOPIC_STRUM)) {
        ag_strum_msg_t strum;
        if (!ag_decode_strum(data, len, &strum)) return 0;
        g_last_strum_seq = strum.seq;

        /* Desync rescue: if airguitar-neck restarted while AtomS3 Lite was
         * already calibrated (sending strum instead of control), auto-lock
         * reference on first strum so neck X movement is never permanently stuck. */
        if (!g_nt.calibrated) {
            do_calibrate(now_ms, strum.seq, strum.t_atom_ms, "auto_cal_on_strum");
        }

        /* Emit airguitar.play FIRST with zero blocking I2C or QSPI display calls!
         * Touch & IMU are already kept fresh every ~15-20 ms by k32_tick. */
        uint8_t latch_fret = g_nt.fret;
        int32_t latch_xmm = (int32_t)(g_nt.x_filt_mm + (g_nt.x_filt_mm >= 0.0f ? 0.5f : -0.5f));
        nt_latch_strum(&g_nt, now_ms, NT_LOOKBACK_MS, &latch_fret, &latch_xmm);

        uint8_t pm = (uint8_t)(strum.pluck_mask & AG_ALL_STRINGS_MASK);

        ag_play_msg_t play;
        play.seq = strum.seq;
        play.calibrated = g_nt.calibrated;
        if (pm != 0u) {
            /* Individual string pluck / swipe from Mosaico #2 strummer:
             * play ONLY the plucked string(s). If other strings are held on
             * Mosaico #1 but the plucked string itself is not fretted, ring
             * it open (fret 0); otherwise apply the latched neck fret. */
            play.strings_mask = pm;
            if (g_strings_mask != 0u && (pm & g_strings_mask) == 0u) {
                play.fret = 0u;
            } else {
                play.fret = latch_fret;
            }
        } else {
            play.fret = latch_fret;
            play.strings_mask = g_strings_mask;
        }
        play.x_mm = latch_xmm;
        play.t_atom_ms = strum.t_atom_ms;
        play.t_mosaico_ms = now_ms;

        uint32_t n = ag_encode_play(ev_buf, sizeof(ev_buf), &play);
        int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_PLAY, AG_TOPIC_PLAY_LEN, ev_buf, n) : K32_ERR_TOOBIG;
        g_play_count++;

        /* Schedule visual strum flash for next k32_tick (never block k32_event!) */
        if (pm != 0u) {
            g_pluck_flash_mask = pm;
            g_flash_mask = pm;
        } else {
            g_pluck_flash_mask = 0u;
            g_flash_mask = (g_strings_mask != 0u) ? g_strings_mask : AG_ALL_STRINGS_MASK;
        }
        g_flash_until_ms = now_ms + 140;

        char sbuf[32];
        ag_format_strings_mask(play.strings_mask, sbuf, sizeof(sbuf));
        out_len = 0u;
        put("airguitar-neck: play t_mos="); put_i64(now_ms);
        put(" t_atom="); put_i64(strum.t_atom_ms);
        put(" seq="); put_u64(play.seq);
        put(" cal="); put_u64(play.calibrated);
        put(" fret="); put_u64(play.fret);
        put(" raw_fret="); put_u64(g_nt.raw_fret);
        put(" x_mm="); put_i64(play.x_mm);
        put(" mask="); put_hex2(play.strings_mask);
        put(" pm="); put_hex2(pm);
        put(" strings="); put(sbuf);
        put(" emit_rc="); put_i64(rc);
        log_out();
        return 0;
    }

    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    int64_t dt_ms = now_ms - g_last_tick_ms;
    if (dt_ms <= 0) dt_ms = 10;
    if (dt_ms > 60) dt_ms = 60;
    g_last_tick_ms = now_ms;

    /* 1. Read BMI270 IMU and update 3D orientation + local-X neck tracker */
    if (g_imu.ready) {
        float ax, ay, az, gx, gy, gz;
        if (bmi270_wasm_read(&g_imu, &ax, &ay, &az, &gx, &gy, &gz) == 0) {
            uint8_t prev_fret = g_nt.fret;
            nt_update_imu(&g_nt, ax, ay, az, gx, gy, gz, (float)dt_ms * 0.001f, now_ms);
            if (g_nt.calibrated && g_nt.fret != prev_fret) {
                log_fret_change(now_ms, prev_fret, g_nt.fret);
                (void)emit_state(now_ms);
            }
        }
    }

    /* 2. Poll 5-point touch panel */
    poll_touch(now_ms);

    /* 3. Periodic telemetry heartbeat (250 ms while moving, 1000 ms idle) */
    int64_t hb_ms = (g_nt.calibrated && !g_nt.is_stationary) ? 250 : 1000;
    if ((now_ms - g_last_state_emit_ms) >= hb_ms) {
        (void)emit_state(now_ms);
    }

    /* 4. Dirty-region AMOLED refresh */
    update_display(now_ms);

    /* Return 1 to request fast 10 ms ticks for IMU + touch responsiveness */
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

    /* Strip optional Ingress prefixes (/airguitar/neck or /neck) */
    const char* path = uri;
    if (path_starts_with(path, path_len, "/airguitar/neck")) {
        path += 15u;
        path_len -= 15u;
    } else if (path_starts_with(path, path_len, "/neck")) {
        path += 5u;
        path_len -= 5u;
    }
    if (path_len == 0u) {
        path = "/";
        path_len = 1u;
    }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/calibrate") || path_eq(path, path_len, "/cal")) {
        if (query_has_str(q, uri_end, "action", "reset")) {
            do_reset(now_ms, 0u, now_ms);
        } else {
            do_calibrate(now_ms, 0u, now_ms, "http_calibrate");
        }
        build_status_json(now_ms);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/sim")) {
        int32_t v = 0;
        uint8_t prev_fret = g_nt.fret;
        uint8_t prev_mask = g_strings_mask;
        int state_changed = 0;

        if (query_get_i32(q, uri_end, "clear", &v) && v != 0) {
            g_sim_touch_override = 0u;
            g_sim_strings_mask = 0u;
            g_strings_mask = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) g_touch_x[s] = -1;
            state_changed = 1;
        }

        if (query_get_i32(q, uri_end, "cal", &v)) {
            if (v) {
                do_calibrate(now_ms, 0u, now_ms, "sim_calibrate");
            } else {
                do_reset(now_ms, 0u, now_ms);
            }
            state_changed = 1;
        }

        if (query_get_i32(q, uri_end, "imu", &v) && v != 0) {
            int32_t ax_m = 0, ay_m = 0, az_m = 9807;
            int32_t gx_m = 0, gy_m = 0, gz_m = 0;
            int32_t dt_ms = 10, steps = 1, align = 0;
            (void)query_get_i32(q, uri_end, "ax", &ax_m);
            (void)query_get_i32(q, uri_end, "ay", &ay_m);
            (void)query_get_i32(q, uri_end, "az", &az_m);
            (void)query_get_i32(q, uri_end, "gx", &gx_m);
            (void)query_get_i32(q, uri_end, "gy", &gy_m);
            (void)query_get_i32(q, uri_end, "gz", &gz_m);
            (void)query_get_i32(q, uri_end, "dt_ms", &dt_ms);
            (void)query_get_i32(q, uri_end, "steps", &steps);
            (void)query_get_i32(q, uri_end, "align", &align);
            if (dt_ms < 2) dt_ms = 2;
            if (dt_ms > 60) dt_ms = 60;
            if (steps < 1) steps = 1;
            if (steps > 500) steps = 500;

            float ax = (float)ax_m * 0.001f;
            float ay = (float)ay_m * 0.001f;
            float az = (float)az_m * 0.001f;
            float gx = (float)gx_m * 0.001f;
            float gy = (float)gy_m * 0.001f;
            float gz = (float)gz_m * 0.001f;

            if (align) {
                g_nt.have_imu_sample = 1u;
                g_nt.ax_meas = ax; g_nt.ay_meas = ay; g_nt.az_meas = az;
                nt_align_to_accel(&g_nt, ax, ay, az);
            }
            for (int32_t s = 0; s < steps; s++) {
                nt_update_imu(&g_nt, ax, ay, az, gx, gy, gz, (float)dt_ms * 0.001f, now_ms);
            }
            nt_ring_fill(&g_nt, now_ms);
            state_changed = 1;
        }

        if (query_get_i32(q, uri_end, "x_mm", &v)) {
            if (!g_nt.calibrated) g_nt.calibrated = 1u;
            nt_set_sim_position(&g_nt, (float)v, now_ms);
            state_changed = 1;
        }

        if (query_get_i32(q, uri_end, "fret", &v)) {
            if (v < 0) v = 0;
            if (v > (int32_t)AG_MAX_FRET) v = (int32_t)AG_MAX_FRET;
            if (!g_nt.calibrated) g_nt.calibrated = 1u;
            nt_set_sim_position(&g_nt, (float)v * g_nt.mm_per_fret, now_ms);
            state_changed = 1;
        }

        int32_t mask_v = -1;
        if (query_get_i32(q, uri_end, "strings", &v)) mask_v = v;
        else if (query_get_i32(q, uri_end, "mask", &v)) mask_v = v;
        if (mask_v >= 0) {
            g_sim_touch_override = 1u;
            g_sim_strings_mask = (uint8_t)(mask_v & AG_ALL_STRINGS_MASK);
            g_strings_mask = g_sim_strings_mask;
            g_touch_count = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                if (g_strings_mask & (1u << s)) {
                    g_touch_count++;
                    g_touch_x[s] = 240;
                } else {
                    g_touch_x[s] = -1;
                }
            }
            state_changed = 1;
        }

        if (g_nt.fret != prev_fret) {
            log_fret_change(now_ms, prev_fret, g_nt.fret);
        }
        if (g_strings_mask != prev_mask) {
            log_touch_change(now_ms, prev_mask, g_strings_mask, g_touch_count);
        }
        if (state_changed) {
            (void)emit_state(now_ms);
            update_display(now_ms);
        }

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
    put("{\"ok\":false,\"error\":\"GET /status, POST /calibrate, POST /sim\"}\n");
    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write(out_buf, out_len);
    k32_resp_end();
    return 404;
}
