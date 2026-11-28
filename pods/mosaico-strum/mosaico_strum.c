/*
 * airguitar-mosaico-strum: Dedicated ESP-Mosaico #2 480x480 AMOLED 6-string
 * Strum & Pluck Guitar Body Wasm pod for Geektar (kube32 air guitar).
 *
 * Features:
 *   - 480x480 AMOLED guitar soundboard UI:
 *       * Top HUD (y = 0..88): tappable SET REF pill (left, emits
 *         airguitar.control calibrate to Mosaico #1), GEEKTAR STRUM header +
 *         live scaled strum/pluck counter (center), tappable RESET pill
 *         (right, emits airguitar.control reset to Mosaico #1).
 *       * 6 horizontal strings (y = 96..479, 64 px/lane) matching Mosaico #1
 *         top-to-bottom: e4 (bit 5, thin) -> B3 -> G3 -> D3 -> A2 -> E2
 *         (bit 0, thick), graduated thickness 2..7 px, crisp left string
 *         badges, acoustic sound-hole rosette accent, and 140 ms per-string
 *         bright flash + touch ripple rendered via fast single-blit dirty
 *         strips (zero flicker, zero QSPI delay in idle ticks).
 *   - 100 Hz 5-point capacitive touch engine (k32_tick returns 1):
 *       * Individual Pluck & multi-finger fingerpicking (up to 5 fingers):
 *         new touch on string(s) emits airguitar.strum with pluck_mask
 *         ("pm": 1..63). Simultaneous taps combine into one chord pluck.
 *       * Continuous Swipe Strum (down-strum, up-strum, slow arpeggios,
 *         partial strums): tracks active fingers frame-to-frame (ID match +
 *         nearest-neighbor fallback within 96 px, 8 px boundary hysteresis)
 *         and fires every crossed string in sweep order even on fast swipes.
 *       * Per-string refractory debounce (default 65 ms, configurable via
 *         REFRACT_MS env or POST /config?refract_ms=...) prevents resting or
 *         jittery fingers from double-triggering.
 *       * Unique seq base 200000 (no collision with AtomS3 Lite 1.. or
 *         camera 100000..).
 *   - HTTP API (port 7000; accepts /mosaico-strum or /airguitar/mosaico-strum):
 *       GET  / or /status
 *       POST /pluck?mask=1   (or ?string=0..5)
 *       POST /strum?mask=63  (mask=0 sends legacy full strum with pm omitted)
 *       POST /calibrate
 *       POST /reset
 *       POST /config?refract_ms=65
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

/* ---- Display geometry (480x480 AMOLED, RGB565) ----------------------- */
#define DISP_W_DEFAULT       480
#define DISP_H_DEFAULT       480
#define HUD_H                88
#define DIV_Y                88
#define DIV_H                8
#define BODY_Y0              96   /* 96 + 6 * 64 = 480 exact */
#define LANE_H               64

#define LABEL_W              56   /* Left string badge strip x = 0..55 */
#define BRIDGE_X0            460  /* Right bridge saddle accent x = 460..479 */
#define STRIP_X0             LABEL_W
#define STRIP_W              (BRIDGE_X0 - LABEL_W) /* 404 px */
#define STRIP_HALF_H         12   /* 24 px strip -> 404*24*2 = 19,392 B */
#define STRIP_H              (STRIP_HALF_H * 2)

/* Sound-hole rosette geometry (centered on guitar soundboard) */
#define HOLE_CX              264
#define HOLE_CY              288
#define HOLE_R_INNER         116
#define HOLE_R_RING1         126
#define HOLE_R_RING2         134
#define HOLE_R_OUTER         140

/* Top HUD pill hitboxes */
#define PILL_Y0              14
#define PILL_Y1              74
#define CAL_X0               12
#define CAL_X1               148
#define RST_X0               332
#define RST_X1               468

/* Touch & strumming timing */
#define MAX_FINGERS          5u
#define DEFAULT_SEQ_BASE     200000u
#define DEFAULT_REFRACT_MS   65u
#define FLASH_DURATION_MS    140
#define PILL_FLASH_MS        220
#define MATCH_MAX_DIST2      (180 * 180)
#define LANE_HYST_PX         8
#define FINGER_GRACE_MS      25
#define DISPLAY_MIN_STEP_MS  28   /* <= 35 Hz dirty redraw ceiling */

/* RGB565 palette (coordinated with airguitar-neck) */
#define C_BG_HUD             0x10A2u  /* deep charcoal */
#define C_HUD_DIV            0x39E7u  /* slate divider */
#define C_WOOD_A             0x18A1u  /* dark mahogany lane A */
#define C_WOOD_B             0x20E2u  /* dark mahogany lane B */
#define C_HOLE_BG            0x0841u  /* deep acoustic sound-hole */
#define C_ROSETTE_1          0x8A83u  /* warm bronze inlay */
#define C_ROSETTE_2          0xBBE6u  /* pale spruce/gold ring */
#define C_LABEL_BG           0x1082u  /* badge gutter */
#define C_LABEL_BORDER       0x3186u
#define C_BRIDGE_METAL       0x52AAu
#define C_BRIDGE_PIN         0xC618u

#define C_WHITE              0xFFFFu
#define C_GRAY               0x9CD3u
#define C_DIM                0x5AEBu
#define C_GREEN              0x07E8u
#define C_GREEN_BG           0x0320u
#define C_GREEN_FLASH        0x5FEFu
#define C_AMBER              0xFD20u
#define C_AMBER_BG           0x6100u
#define C_AMBER_FLASH        0xFEA0u
#define C_CYAN               0x07FFu
#define C_GOLD               0xFFE0u

/* Unplucked metallic string colors (E2 wound bronze -> E4 bright steel) */
static const uint16_t kStringIdleColor[AG_NUM_STRINGS] = {
    0xC4A5u,  /* 0: E2 low wound bronze */
    0xCCEAu,  /* 1: A2 */
    0xD52Eu,  /* 2: D3 */
    0xB596u,  /* 3: G3 steel */
    0xCE59u,  /* 4: B3 */
    0xDEFBu   /* 5: E4 high bright steel */
};

/* Plucked / active string glow colors (matches Mosaico #1 fret neck!) */
static const uint16_t kStringHotColor[AG_NUM_STRINGS] = {
    0xF9A6u,  /* 0: E2 coral red */
    0xFCA0u,  /* 1: A2 orange */
    0xFFE0u,  /* 2: D3 yellow */
    0x07ECu,  /* 3: G3 emerald */
    0x07FFu,  /* 4: B3 cyan */
    0xB81Fu   /* 5: E4 violet */
};

static const int32_t kStringThickness[AG_NUM_STRINGS] = { 7, 6, 5, 4, 3, 2 };
static const char kStringBadgeChar[AG_NUM_STRINGS] = { 'E', 'A', 'D', 'G', 'B', 'e' };

/* ---- Static buffers (total < 28 KiB, fits inside 64 KiB linear memory) - */
static uint8_t  g_req_buf[1024];
static char     g_out_buf[1280];
static uint32_t g_out_len = 0u;
static char     g_ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
static uint16_t g_strip_buf[STRIP_W * STRIP_H];
static uint16_t g_blit_buf[96u * 20u];

/* ---- Hardware & configuration state ---------------------------------- */
static int32_t  g_disp_w = DISP_W_DEFAULT;
static int32_t  g_disp_h = DISP_H_DEFAULT;
static uint8_t  g_disp_ok = 0u;
static uint8_t  g_touch_ok = 0u;
static uint32_t g_refract_ms = DEFAULT_REFRACT_MS;

/* ---- Strumming & finger tracking state ------------------------------- */
typedef struct {
    uint8_t  active;
    uint8_t  string_idx;
    uint32_t touch_id;
    int32_t  x;
    int32_t  y;
    int64_t  last_seen_ms;
} finger_slot_t;

static finger_slot_t g_fingers[MAX_FINGERS];
static uint32_t g_active_fingers = 0u;
static uint8_t  g_cal_latched = 0u;
static uint8_t  g_rst_latched = 0u;

static uint32_t g_seq = DEFAULT_SEQ_BASE;
static uint32_t g_strum_count = 0u;
static uint32_t g_pluck_count = 0u;
static uint32_t g_swipe_count = 0u;
static uint32_t g_ctrl_count = 0u;
static uint32_t g_last_seq = 0u;
static uint8_t  g_last_pm = 0u;
static int32_t  g_last_emit_rc = 0;
static int64_t  g_last_ev_ms = 0;

static int64_t  g_last_fire_ms[AG_NUM_STRINGS];
static int64_t  g_flash_until_ms[AG_NUM_STRINGS];
static int32_t  g_ripple_x[AG_NUM_STRINGS];
static int64_t  g_div_flash_until_ms = 0;
static int64_t  g_cal_flash_until_ms = 0;
static int64_t  g_rst_flash_until_ms = 0;

/* UI dirty-diff state */
static int64_t  g_last_draw_ms = 0;
static uint32_t g_ui_count = 0xFFFFFFFFu;
static uint8_t  g_ui_div_hot = 0xFFu;
static uint8_t  g_ui_cal_hot = 0xFFu;
static uint8_t  g_ui_rst_hot = 0xFFu;
static uint8_t  g_ui_str_hot[AG_NUM_STRINGS];
static int32_t  g_ui_str_rx[AG_NUM_STRINGS];

/* ---- Freestanding string / JSON helpers ------------------------------ */
static uint32_t slen(const char* s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
}

static void put_n(const char* s, uint32_t n) {
    while (n-- && g_out_len < sizeof(g_out_buf)) g_out_buf[g_out_len++] = *s++;
}

static void put(const char* s) { put_n(s, slen(s)); }

static void put_ch(char c) {
    if (g_out_len < sizeof(g_out_buf)) g_out_buf[g_out_len++] = c;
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
    if (g_out_len > 0u) k32_log(g_out_buf, g_out_len);
}

static uint32_t env_u32(const char* key, uint32_t def) {
    char b[16];
    int32_t n = k32_env_get(key, slen(key), b, sizeof(b) - 1u);
    if (n <= 0) return def;
    uint32_t v = 0u;
    for (int32_t i = 0; i < n; i++) {
        if (b[i] < '0' || b[i] > '9') return def;
        v = v * 10u + (uint32_t)(b[i] - '0');
    }
    return v;
}

static int mem_eq(const char* s, uint32_t n, const char* lit) {
    uint32_t m = slen(lit);
    if (n != m) return 0;
    for (uint32_t i = 0u; i < n; i++) if (s[i] != lit[i]) return 0;
    return 1;
}

static int starts_with(const char* s, uint32_t n, const char* pre) {
    uint32_t m = slen(pre);
    if (n < m) return 0;
    for (uint32_t i = 0u; i < m; i++) if (s[i] != pre[i]) return 0;
    return 1;
}

static int query_get_i32(const char* q, uint32_t qlen, const char* key, int32_t* out) {
    uint32_t klen = slen(key);
    uint32_t p = 0u;
    while (p < qlen) {
        uint32_t amp = p;
        while (amp < qlen && q[amp] != '&') amp++;
        if (amp - p > klen && q[p + klen] == '=') {
            uint32_t j = 0u;
            while (j < klen && q[p + j] == key[j]) j++;
            if (j == klen) {
                uint32_t v = p + klen + 1u;
                int neg = 0;
                if (v < amp && q[v] == '-') { neg = 1; v++; }
                else if (v < amp && q[v] == '+') { v++; }
                if (v >= amp || q[v] < '0' || q[v] > '9') return 0;
                int32_t acc = 0;
                while (v < amp && q[v] >= '0' && q[v] <= '9') {
                    acc = acc * 10 + (q[v] - '0');
                    v++;
                }
                *out = neg ? -acc : acc;
                return 1;
            }
        }
        p = (amp < qlen) ? amp + 1u : qlen;
    }
    return 0;
}

/* ---- Compact 3x5 scaled block font (single k32_display_blit call) ---- */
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
        case 'A': return 0x7BEAu;
        case 'B': return 0x6BEFu;
        case 'D': return 0x6B6Eu;
        case 'E': return 0x79E7u;
        case 'e': return 0x07F7u; /* compact lowercase e for high-e badge */
        case 'F': return 0x79E4u;
        case 'G': return 0x79B7u;
        case 'K': return 0x5AEAu;
        case 'M': return 0x7F6Du;
        case 'P': return 0x7BE4u;
        case 'R': return 0x7BEAu;
        case 'S': return 0x79CFu;
        case 'T': return 0x7492u;
        case 'U': return 0x5B6Fu;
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

/* ---- Geometry & background color lookup ------------------------------ */
/* Lane 0 (top) = string 5 (e4), Lane 5 (bottom) = string 0 (E2). */
static inline uint32_t string_lane(uint32_t s) {
    return (AG_NUM_STRINGS - 1u) - s;
}

static inline int32_t string_center_y(uint32_t s) {
    return BODY_Y0 + (int32_t)string_lane(s) * LANE_H + (LANE_H / 2);
}

static inline uint16_t body_pixel_bg(int32_t x, int32_t y, uint32_t lane) {
    int32_t dx = x - HOLE_CX;
    int32_t dy = y - HOLE_CY;
    int32_t r2 = dx * dx + dy * dy;
    if (r2 <= HOLE_R_INNER * HOLE_R_INNER) return C_HOLE_BG;
    if (r2 <= HOLE_R_RING1 * HOLE_R_RING1) return C_ROSETTE_1;
    if (r2 <= HOLE_R_RING2 * HOLE_R_RING2) return C_HOLE_BG;
    if (r2 <= HOLE_R_OUTER * HOLE_R_OUTER) return C_ROSETTE_2;
    return (lane & 1u) ? C_WOOD_B : C_WOOD_A;
}

/* ---- Display drawing (dirty-region, single-blit strips) -------------- */
static NOINLINE void draw_pill(int32_t x0, int32_t x1, const char* label, uint16_t bg, uint16_t border, uint16_t fg) {
    int32_t w = x1 - x0;
    int32_t h = PILL_Y1 - PILL_Y0;
    (void)k32_display_rect(x0, PILL_Y0, w, h, border);
    (void)k32_display_rect(x0 + 2, PILL_Y0 + 2, w - 4, h - 4, bg);
    uint32_t n = slen(label);
    int32_t tw = (int32_t)n * 8 - 2;
    int32_t tx = x0 + (w - tw) / 2;
    int32_t ty = PILL_Y0 + (h - 10) / 2;
    draw_big_str(tx, ty, label, 2, fg, bg);
}

static NOINLINE void draw_counter(uint32_t count) {
    char digits[6];
    uint32_t c = count % 10000u;
    digits[0] = (char)('0' + (c / 1000u) % 10u);
    digits[1] = (char)('0' + (c / 100u) % 10u);
    digits[2] = (char)('0' + (c / 10u) % 10u);
    digits[3] = (char)('0' + (c % 10u));
    digits[4] = '\0';
    /* 4 chars at scale 3 -> width = 4*12 - 3 = 45 px, height = 15 px */
    draw_big_str(217, 50, digits, 3, C_GOLD, C_BG_HUD);
}

static NOINLINE void draw_string_badge(uint32_t s, uint8_t hot) {
    uint32_t lane = string_lane(s);
    int32_t y0 = BODY_Y0 + (int32_t)lane * LANE_H;
    uint16_t bg = hot ? kStringHotColor[s] : C_LABEL_BG;
    uint16_t fg = hot ? C_BG_HUD : kStringHotColor[s];
    (void)k32_display_rect(4, y0 + 10, LABEL_W - 10, LANE_H - 20, bg);
    char ch[2];
    ch[0] = kStringBadgeChar[s];
    ch[1] = '\0';
    draw_big_str(20, y0 + 24, ch, 3, fg, bg);
}

/* Render one 404x24 string strip (background + rosette + string + glow + touch dot) in ONE blit */
static NOINLINE void draw_string_strip(uint32_t s, uint8_t hot, int32_t ripple_x) {
    uint32_t lane = string_lane(s);
    int32_t cy = string_center_y(s);
    int32_t y0 = cy - STRIP_HALF_H;
    int32_t thick = kStringThickness[s];
    int32_t half_t = thick / 2;
    int32_t str_top = STRIP_HALF_H - half_t;
    int32_t str_bot = str_top + thick;
    uint16_t str_col = hot ? C_WHITE : kStringIdleColor[s];
    uint16_t glow_col = kStringHotColor[s];
    int32_t rx = (ripple_x >= STRIP_X0 && ripple_x < BRIDGE_X0) ? (ripple_x - STRIP_X0) : -1;

    for (int32_t ry = 0; ry < STRIP_H; ry++) {
        int32_t sy = y0 + ry;
        uint16_t* row = g_strip_buf + ry * STRIP_W;
        int is_core = (ry >= str_top && ry < str_bot);
        int is_glow = hot && (ry >= str_top - 4 && ry < str_bot + 4);
        int is_shadow = (!hot) && (ry == str_bot);
        for (int32_t x = 0; x < STRIP_W; x++) {
            uint16_t col;
            if (is_core) {
                col = str_col;
            } else if (is_glow) {
                col = glow_col;
            } else if (is_shadow) {
                col = 0x0841u;
            } else {
                col = body_pixel_bg(STRIP_X0 + x, sy, lane);
            }
            if (rx >= 0) {
                int32_t dx = x - rx;
                int32_t dy = ry - STRIP_HALF_H;
                int32_t d2 = dx * dx + dy * dy;
                if (d2 <= 36) col = C_WHITE;
                else if (d2 <= 81) col = glow_col;
            }
            row[x] = col;
        }
    }
    (void)k32_display_blit(STRIP_X0, y0, STRIP_W, STRIP_H, g_strip_buf);
}

static NOINLINE void draw_full_screen(void) {
    /* Top HUD */
    (void)k32_display_rect(0, 0, g_disp_w, HUD_H, C_BG_HUD);
    (void)k32_display_text(176, 14, "GEEKTAR STRUM", 13u, C_CYAN, C_BG_HUD);
    (void)k32_display_text(176, 30, "TAP OR SWIPE!", 13u, C_GRAY, C_BG_HUD);
    draw_pill(CAL_X0, CAL_X1, "SET REF", C_GREEN_BG, C_GREEN, C_WHITE);
    draw_pill(RST_X0, RST_X1, "RESET", C_AMBER_BG, C_AMBER, C_WHITE);
    draw_counter(g_strum_count);
    (void)k32_display_rect(0, DIV_Y, g_disp_w, DIV_H, C_HUD_DIV);

    /* Left badge gutter & right bridge bar */
    (void)k32_display_rect(0, BODY_Y0, LABEL_W, g_disp_h - BODY_Y0, C_LABEL_BG);
    (void)k32_display_rect(LABEL_W - 2, BODY_Y0, 2, g_disp_h - BODY_Y0, C_LABEL_BORDER);
    (void)k32_display_rect(BRIDGE_X0, BODY_Y0, g_disp_w - BRIDGE_X0, g_disp_h - BODY_Y0, C_BRIDGE_METAL);

    /* Soundboard background with acoustic rosette, rendered in horizontal bands via g_strip_buf */
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        uint32_t lane = string_lane(s);
        int32_t lane_y0 = BODY_Y0 + (int32_t)lane * LANE_H;
        /* Render top & bottom portions of lane (outside string strip) using g_strip_buf */
        for (int32_t y_off = 0; y_off < LANE_H; y_off += STRIP_H) {
            int32_t bh = LANE_H - y_off;
            if (bh > STRIP_H) bh = STRIP_H;
            for (int32_t ry = 0; ry < bh; ry++) {
                int32_t sy = lane_y0 + y_off + ry;
                uint16_t* row = g_strip_buf + ry * STRIP_W;
                for (int32_t x = 0; x < STRIP_W; x++) {
                    row[x] = body_pixel_bg(STRIP_X0 + x, sy, lane);
                }
            }
            (void)k32_display_blit(STRIP_X0, lane_y0 + y_off, STRIP_W, bh, g_strip_buf);
        }
        /* Subtle lane separator line */
        if (lane > 0u) {
            (void)k32_display_rect(0, lane_y0, LABEL_W - 2, 1, C_LABEL_BORDER);
        }
        /* Bridge pin dot */
        int32_t cy = string_center_y(s);
        (void)k32_display_rect(BRIDGE_X0 + 6, cy - 4, 8, 8, C_BRIDGE_PIN);
        draw_string_badge(s, 0u);
        draw_string_strip(s, 0u, -1);
        g_ui_str_hot[s] = 0u;
        g_ui_str_rx[s] = -1;
    }

    g_ui_count = g_strum_count;
    g_ui_div_hot = 0u;
    g_ui_cal_hot = 0u;
    g_ui_rst_hot = 0u;
}

static NOINLINE void update_display(int64_t now_ms) {
    if (!g_disp_ok) return;
    if ((now_ms - g_last_draw_ms) < DISPLAY_MIN_STEP_MS) return;

    int drew = 0;
    uint8_t div_hot = (now_ms < g_div_flash_until_ms) ? 1u : 0u;
    if (div_hot != g_ui_div_hot) {
        (void)k32_display_rect(0, DIV_Y, g_disp_w, DIV_H, div_hot ? C_GOLD : C_HUD_DIV);
        g_ui_div_hot = div_hot;
        drew = 1;
    }

    uint8_t cal_hot = (now_ms < g_cal_flash_until_ms) ? 1u : 0u;
    if (cal_hot != g_ui_cal_hot) {
        draw_pill(CAL_X0, CAL_X1, "SET REF",
                  cal_hot ? C_GREEN_FLASH : C_GREEN_BG,
                  cal_hot ? C_WHITE : C_GREEN,
                  cal_hot ? C_BG_HUD : C_WHITE);
        g_ui_cal_hot = cal_hot;
        drew = 1;
    }

    uint8_t rst_hot = (now_ms < g_rst_flash_until_ms) ? 1u : 0u;
    if (rst_hot != g_ui_rst_hot) {
        draw_pill(RST_X0, RST_X1, "RESET",
                  rst_hot ? C_AMBER_FLASH : C_AMBER_BG,
                  rst_hot ? C_WHITE : C_AMBER,
                  rst_hot ? C_BG_HUD : C_WHITE);
        g_ui_rst_hot = rst_hot;
        drew = 1;
    }

    if (g_strum_count != g_ui_count) {
        draw_counter(g_strum_count);
        g_ui_count = g_strum_count;
        drew = 1;
    }

    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        uint8_t hot = (now_ms < g_flash_until_ms[s]) ? 1u : 0u;
        int32_t rx = hot ? g_ripple_x[s] : -1;
        if (hot != g_ui_str_hot[s] || rx != g_ui_str_rx[s]) {
            if (hot != g_ui_str_hot[s]) {
                draw_string_badge(s, hot);
            }
            draw_string_strip(s, hot, rx);
            g_ui_str_hot[s] = hot;
            g_ui_str_rx[s] = rx;
            drew = 1;
        }
    }

    if (drew) g_last_draw_ms = now_ms;
}

/* ---- Event emission & structured logging ----------------------------- */
static NOINLINE int32_t emit_control(uint32_t action, int64_t now_ms, const char* src) {
    ag_control_msg_t m;
    m.seq = ++g_seq;
    m.t_atom_ms = now_ms;
    m.action = action;
    m.press_ms = 0u;

    uint32_t n = ag_encode_control(g_ev_buf, sizeof(g_ev_buf), &m);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_CONTROL, AG_TOPIC_CONTROL_LEN, g_ev_buf, n)
                          : K32_ERR_TOOBIG;
    g_ctrl_count++;
    g_last_seq = m.seq;
    g_last_emit_rc = rc;
    g_last_ev_ms = now_ms;

    if (action == AG_CTRL_CALIBRATE || action == AG_CTRL_RECALIBRATE) {
        g_cal_flash_until_ms = now_ms + PILL_FLASH_MS;
    } else if (action == AG_CTRL_RESET) {
        g_rst_flash_until_ms = now_ms + PILL_FLASH_MS;
    }

    g_out_len = 0u;
    put("airguitar-mosaico-strum: t_ms="); put_i64(now_ms);
    put(" ev="); put(ag_ctrl_action_name(action));
    put(" seq="); put_u64(m.seq);
    put(" src="); put(src);
    put(" rc="); put_i64(rc);
    log_out();
    return rc;
}

static NOINLINE int32_t emit_strum_pm(uint8_t pluck_mask, int64_t now_ms, const char* ev_kind,
                                      uint32_t pts_cnt, int32_t touch_x) {
    ag_strum_msg_t m;
    m.seq = ++g_seq;
    m.t_atom_ms = now_ms;
    m.press_ms = 24u;
    m.pluck_mask = (uint8_t)(pluck_mask & AG_ALL_STRINGS_MASK);

    uint32_t n = ag_encode_strum(g_ev_buf, sizeof(g_ev_buf), &m);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_STRUM, AG_TOPIC_STRUM_LEN, g_ev_buf, n)
                          : K32_ERR_TOOBIG;

    g_strum_count++;
    g_last_seq = m.seq;
    g_last_pm = m.pluck_mask;
    g_last_emit_rc = rc;
    g_last_ev_ms = now_ms;
    g_div_flash_until_ms = now_ms + 120;

    uint8_t flash_bits = (m.pluck_mask != 0u) ? m.pluck_mask : AG_ALL_STRINGS_MASK;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (flash_bits & (1u << s)) {
            g_last_fire_ms[s] = now_ms;
            g_flash_until_ms[s] = now_ms + FLASH_DURATION_MS;
            if (touch_x >= 0) {
                g_ripple_x[s] = (touch_x >= STRIP_X0 && touch_x < BRIDGE_X0) ? touch_x : HOLE_CX;
            }
        }
    }

    char sbuf[32];
    ag_format_strings_mask(flash_bits, sbuf, sizeof(sbuf));
    g_out_len = 0u;
    put("airguitar-mosaico-strum: t_ms="); put_i64(now_ms);
    put(" ev="); put(ev_kind);
    put(" seq="); put_u64(m.seq);
    put(" pm="); put_u64(m.pluck_mask);
    put(" strings="); put(sbuf);
    put(" pts="); put_u64(pts_cnt);
    put(" rc="); put_i64(rc);
    log_out();
    return rc;
}

/* ---- 100 Hz 5-point touch pluck & continuous swipe engine ------------ */
static inline uint8_t y_to_string(int32_t py) {
    int32_t lane = (py - BODY_Y0) / LANE_H;
    if (lane < 0) lane = 0;
    if (lane >= (int32_t)AG_NUM_STRINGS) lane = (int32_t)AG_NUM_STRINGS - 1;
    return (uint8_t)((AG_NUM_STRINGS - 1u) - (uint32_t)lane);
}

/* Lane mapping with +/- LANE_HYST_PX deadband around current string's borders */
static inline uint8_t y_to_string_hyst(int32_t py, uint8_t prev_s) {
    uint32_t prev_lane = string_lane(prev_s);
    int32_t lane_top = BODY_Y0 + (int32_t)prev_lane * LANE_H;
    int32_t lane_bot = lane_top + LANE_H;
    if (py >= (lane_top - LANE_HYST_PX) && py < (lane_bot + LANE_HYST_PX)) {
        return prev_s;
    }
    return y_to_string(py);
}

static NOINLINE void poll_touch(int64_t now_ms) {
    if (!g_touch_ok) return;

    k32_touch_point_t pts[MAX_FINGERS];
    int32_t n = k32_touch_read(pts, MAX_FINGERS);
    if (n < 0) return;
    uint32_t cnt = (uint32_t)n;
    if (cnt > MAX_FINGERS) cnt = MAX_FINGERS;

    uint8_t cal_now = 0u;
    uint8_t rst_now = 0u;
    k32_touch_point_t body_pts[MAX_FINGERS];
    uint32_t body_cnt = 0u;

    for (uint32_t i = 0u; i < cnt; i++) {
        int32_t px = pts[i].x;
        int32_t py = pts[i].y;
        if (py < HUD_H) {
            if (px <= CAL_X1 + 16) cal_now = 1u;
            else if (px >= RST_X0 - 16) rst_now = 1u;
        } else if (py >= BODY_Y0 && py < g_disp_h) {
            body_pts[body_cnt++] = pts[i];
        }
    }

    /* HUD pills: rising-edge debounced calibrate & reset */
    if (cal_now) {
        if (!g_cal_latched) {
            g_cal_latched = 1u;
            (void)emit_control(AG_CTRL_CALIBRATE, now_ms, "touch_hud");
        }
    } else {
        g_cal_latched = 0u;
    }
    if (rst_now) {
        if (!g_rst_latched) {
            g_rst_latched = 1u;
            (void)emit_control(AG_CTRL_RESET, now_ms, "touch_hud");
        }
    } else {
        g_rst_latched = 0u;
    }

    uint8_t slot_matched[MAX_FINGERS];
    int32_t pt_slot[MAX_FINGERS];
    for (uint32_t i = 0u; i < MAX_FINGERS; i++) {
        slot_matched[i] = 0u;
        pt_slot[i] = -1;
    }

    /* Pass 1: exact touch ID match (unconditional distance so fast 300+ px swipes stay tracked!) */
    for (uint32_t p = 0u; p < body_cnt; p++) {
        for (uint32_t k = 0u; k < MAX_FINGERS; k++) {
            if (!g_fingers[k].active || slot_matched[k]) continue;
            if (g_fingers[k].touch_id != body_pts[p].id) continue;
            slot_matched[k] = 1u;
            pt_slot[p] = (int32_t)k;
            break;
        }
    }

    /* Pass 2: nearest-neighbor fallback for unmatched points/slots */
    for (uint32_t p = 0u; p < body_cnt; p++) {
        if (pt_slot[p] >= 0) continue;
        int32_t best_k = -1;
        int32_t best_d2 = MATCH_MAX_DIST2 + 1;
        for (uint32_t k = 0u; k < MAX_FINGERS; k++) {
            if (!g_fingers[k].active || slot_matched[k]) continue;
            int32_t dx = body_pts[p].x - g_fingers[k].x;
            int32_t dy = body_pts[p].y - g_fingers[k].y;
            int32_t d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best_k = (int32_t)k;
            }
        }
        if (best_k >= 0) {
            slot_matched[best_k] = 1u;
            pt_slot[p] = best_k;
        }
    }

    /* Expire unmatched slots past brief contact-dropout grace window */
    for (uint32_t k = 0u; k < MAX_FINGERS; k++) {
        if (g_fingers[k].active && !slot_matched[k]) {
            if ((now_ms - g_fingers[k].last_seen_ms) >= FINGER_GRACE_MS) {
                g_fingers[k].active = 0u;
            }
        }
    }

    /* Process matched held fingers (continuous swipe-strum crossing) */
    for (uint32_t p = 0u; p < body_cnt; p++) {
        int32_t k = pt_slot[p];
        if (k < 0) continue;
        uint8_t prev_s = g_fingers[k].string_idx;
        uint8_t curr_s = y_to_string_hyst(body_pts[p].y, prev_s);
        g_fingers[k].x = body_pts[p].x;
        g_fingers[k].y = body_pts[p].y;
        g_fingers[k].touch_id = body_pts[p].id;
        g_fingers[k].last_seen_ms = now_ms;

        if (curr_s != prev_s) {
            int32_t step = (curr_s > prev_s) ? 1 : -1;
            int32_t cur = (int32_t)prev_s;
            while (cur != (int32_t)curr_s) {
                cur += step;
                uint32_t s = (uint32_t)cur;
                if ((now_ms - g_last_fire_ms[s]) >= (int64_t)g_refract_ms) {
                    g_swipe_count++;
                    (void)emit_strum_pm((uint8_t)(1u << s), now_ms, "swipe", body_cnt, body_pts[p].x);
                }
            }
            g_fingers[k].string_idx = curr_s;
        }
    }

    /* Process brand-new touch points (individual pluck / multi-finger chord pinch) */
    uint8_t new_pluck_mask = 0u;
    for (uint32_t p = 0u; p < body_cnt; p++) {
        if (pt_slot[p] >= 0) continue;
        uint8_t s = y_to_string(body_pts[p].y);
        /* Allocate free slot */
        int32_t free_k = -1;
        for (uint32_t k = 0u; k < MAX_FINGERS; k++) {
            if (!g_fingers[k].active) { free_k = (int32_t)k; break; }
        }
        if (free_k >= 0) {
            g_fingers[free_k].active = 1u;
            g_fingers[free_k].string_idx = s;
            g_fingers[free_k].touch_id = body_pts[p].id;
            g_fingers[free_k].x = body_pts[p].x;
            g_fingers[free_k].y = body_pts[p].y;
            g_fingers[free_k].last_seen_ms = now_ms;
        }
        if ((now_ms - g_last_fire_ms[s]) >= (int64_t)g_refract_ms) {
            new_pluck_mask |= (uint8_t)(1u << s);
            g_ripple_x[s] = (body_pts[p].x >= STRIP_X0 && body_pts[p].x < BRIDGE_X0) ? body_pts[p].x : HOLE_CX;
        }
    }

    if (new_pluck_mask != 0u) {
        g_pluck_count++;
        (void)emit_strum_pm(new_pluck_mask, now_ms, "pluck", body_cnt, -1);
    }

    uint32_t act = 0u;
    for (uint32_t k = 0u; k < MAX_FINGERS; k++) if (g_fingers[k].active) act++;
    g_active_fingers = act;
}

/* ---- Status JSON builder --------------------------------------------- */
static NOINLINE void build_status_json(int64_t now_ms) {
    char sbuf[32];
    ag_format_strings_mask(g_last_pm ? g_last_pm : AG_ALL_STRINGS_MASK, sbuf, sizeof(sbuf));
    g_out_len = 0u;
    put("{\"ok\":true,\"pod\":\"airguitar-mosaico-strum\",\"t_ms\":"); put_i64(now_ms);
    put(",\"disp_ok\":"); put(g_disp_ok ? "true" : "false");
    put(",\"touch_ok\":"); put(g_touch_ok ? "true" : "false");
    put(",\"disp_w\":"); put_i64(g_disp_w);
    put(",\"disp_h\":"); put_i64(g_disp_h);
    put(",\"strums\":"); put_u64(g_strum_count);
    put(",\"plucks\":"); put_u64(g_pluck_count);
    put(",\"swipes\":"); put_u64(g_swipe_count);
    put(",\"ctrl_count\":"); put_u64(g_ctrl_count);
    put(",\"seq\":"); put_u64(g_seq);
    put(",\"active_fingers\":"); put_u64(g_active_fingers);
    put(",\"refract_ms\":"); put_u64(g_refract_ms);
    put(",\"last_event\":{\"seq\":"); put_u64(g_last_seq);
    put(",\"pm\":"); put_u64(g_last_pm);
    put(",\"strings\":\""); put(sbuf);
    put("\",\"t_ms\":"); put_i64(g_last_ev_ms);
    put(",\"emit_rc\":"); put_i64(g_last_emit_rc);
    put("}}\n");
}

/* ---- Pod lifecycle exports ------------------------------------------- */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(g_req_buf) ? (uint32_t)(uintptr_t)g_req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    uint32_t seq_base = env_u32("SEQ_BASE", DEFAULT_SEQ_BASE);
    uint32_t jitter = (k32_random() & 0xFFu) * 16u;
    g_seq = seq_base + jitter;
    g_refract_ms = env_u32("REFRACT_MS", DEFAULT_REFRACT_MS);
    if (g_refract_ms < 20u) g_refract_ms = 20u;
    if (g_refract_ms > 500u) g_refract_ms = 500u;

    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        g_last_fire_ms[s] = -10000;
        g_flash_until_ms[s] = 0;
        g_ripple_x[s] = -1;
        g_ui_str_hot[s] = 0xFFu;
        g_ui_str_rx[s] = -2;
    }
    for (uint32_t k = 0u; k < MAX_FINGERS; k++) {
        g_fingers[k].active = 0u;
    }

    int32_t dw = 0, dh = 0, dfmt = 0;
    if (k32_display_info(&dw, &dh, &dfmt) == 0 && dw > 0 && dh > 0) {
        g_disp_w = dw;
        g_disp_h = dh;
        g_disp_ok = 1u;
    }

    k32_touch_point_t tp[1];
    if (k32_touch_read(tp, 1u) >= 0) {
        g_touch_ok = 1u;
    }

    int64_t now_ms = k32_time_ms();
    g_out_len = 0u;
    put("airguitar-mosaico-strum: t_ms="); put_i64(now_ms);
    put(" ev=init seq_base="); put_u64(g_seq);
    put(" disp="); put_i64(g_disp_w); put("x"); put_i64(g_disp_h);
    put(" disp_ok="); put_u64(g_disp_ok);
    put(" touch_ok="); put_u64(g_touch_ok);
    put(" refract_ms="); put_u64(g_refract_ms);
    log_out();

    if (g_disp_ok) {
        draw_full_screen();
        g_last_draw_ms = now_ms;
    }
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    poll_touch(now_ms);
    update_display(now_ms);
    /* Return 1 to request fast 10 ms ticks (100 Hz touch polling!) */
    return 1;
}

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

    if (starts_with(path, plen, "/airguitar/mosaico-strum")) {
        path += 24u; plen -= 24u;
    } else if (starts_with(path, plen, "/mosaico-strum")) {
        path += 14u; plen -= 14u;
    }
    if (plen == 0u) { path = "/"; plen = 1u; }

    int is_get  = mem_eq(method, mlen, "GET");
    int is_post = mem_eq(method, mlen, "POST");
    int32_t status = 200;

    if (is_get && (mem_eq(path, plen, "/") || mem_eq(path, plen, "/status"))) {
        build_status_json(now_ms);
    } else if (is_post && mem_eq(path, plen, "/pluck")) {
        int32_t mask_v = 1;
        int32_t str_v = -1;
        if (query_get_i32(query, qlen, "string", &str_v) && str_v >= 0 && str_v < (int32_t)AG_NUM_STRINGS) {
            mask_v = 1 << str_v;
        } else {
            (void)query_get_i32(query, qlen, "mask", &mask_v);
        }
        uint8_t pm = (uint8_t)(mask_v & (int32_t)AG_ALL_STRINGS_MASK);
        if (pm == 0u) pm = 1u;
        g_pluck_count++;
        int32_t rc = emit_strum_pm(pm, now_ms, "http_pluck", 0u, HOLE_CX);
        g_out_len = 0u;
        put("{\"ok\":true,\"ev\":\"pluck\",\"seq\":"); put_u64(g_last_seq);
        put(",\"pm\":"); put_u64(pm);
        put(",\"emit_rc\":"); put_i64(rc);
        put("}\n");
    } else if (is_post && mem_eq(path, plen, "/strum")) {
        int32_t mask_v = (int32_t)AG_ALL_STRINGS_MASK;
        (void)query_get_i32(query, qlen, "mask", &mask_v);
        uint8_t pm = (uint8_t)(mask_v & (int32_t)AG_ALL_STRINGS_MASK);
        int32_t rc = emit_strum_pm(pm, now_ms, "http_strum", 0u, HOLE_CX);
        g_out_len = 0u;
        put("{\"ok\":true,\"ev\":\"strum\",\"seq\":"); put_u64(g_last_seq);
        put(",\"pm\":"); put_u64(pm);
        put(",\"emit_rc\":"); put_i64(rc);
        put("}\n");
    } else if (is_post && mem_eq(path, plen, "/calibrate")) {
        int32_t rc = emit_control(AG_CTRL_CALIBRATE, now_ms, "http");
        g_out_len = 0u;
        put("{\"ok\":true,\"ev\":\"calibrate\",\"seq\":"); put_u64(g_last_seq);
        put(",\"emit_rc\":"); put_i64(rc);
        put("}\n");
    } else if (is_post && mem_eq(path, plen, "/reset")) {
        int32_t rc = emit_control(AG_CTRL_RESET, now_ms, "http");
        g_out_len = 0u;
        put("{\"ok\":true,\"ev\":\"reset\",\"seq\":"); put_u64(g_last_seq);
        put(",\"emit_rc\":"); put_i64(rc);
        put("}\n");
    } else if (is_post && mem_eq(path, plen, "/config")) {
        int32_t rv = 0;
        if (query_get_i32(query, qlen, "refract_ms", &rv) && rv >= 20 && rv <= 500) {
            g_refract_ms = (uint32_t)rv;
        }
        g_out_len = 0u;
        put("{\"ok\":true,\"refract_ms\":"); put_u64(g_refract_ms);
        put("}\n");
    } else {
        status = 404;
        g_out_len = 0u;
        put("{\"ok\":false,\"error\":\"not_found\",\"endpoints\":[\"GET /status\",\"POST /pluck?mask=1\",\"POST /strum?mask=63\",\"POST /calibrate\",\"POST /reset\",\"POST /config?refract_ms=65\"]}\n");
    }

    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(g_out_buf, g_out_len);
    k32_resp_end();
    return status;
}
