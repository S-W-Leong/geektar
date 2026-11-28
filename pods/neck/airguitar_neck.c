/*
 * airguitar-neck: ESP-Mosaico #1 (ESP32-S31) 480x480 AMOLED 4-Fret Touch
 * Guitar Fretboard pod (Frets 1-4 + Capo +0/+4/+8 + Mosaico #3 Frets 5-8 merge).
 *
 * Paired with Mosaico #3 (airguitar-neck-ext, Frets 5-8), forms a seamless
 * 2-screen 8-fret (960x480) real-chord guitar fretboard with up to 10
 * simultaneous fingers! Supports true multi-fret chords (G, C, D, Em, Am, F,
 * power chords, solos) across both Mosaico screens, strummed by Mosaico #2
 * (airguitar-mosaico-strum) or AtomS3 Lite.
 *
 * Geometry matches airguitar-neck-ext pixel-for-pixel (HUD_H=96, LANE_H=64,
 * 6 strings e B G D A E top-to-bottom: bit 5 = E4 top -> bit 0 = E2 bottom).
 *
 * Event bus (airguitar_proto.h):
 *   Subscribes: airguitar.control, airguitar.strum, airguitar.neckext
 *   Publishes:  airguitar.state,   airguitar.play (with has_frets=1, f[0..5])
 *
 * HTTP endpoints (port 7000; accepts /status, /neck/status, /airguitar/neck/status):
 *   GET  / or /status
 *   POST /calibrate (?action=reset)
 *   POST /sim       (?f=3,2,0,0,0,3&ext=0,0,5,7,5,0&capo=0|4|8&fret=N&strings=M&clear=1)
 */
#include "k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

/* ---- Display layout (480x480 AMOLED, RGB565, aligned with Mosaico #3) - */
#define DISP_W_DEFAULT       480
#define DISP_H_DEFAULT       480
#define HUD_H                96
#define FRET_BAR_Y0          44
#define FRET_BAR_H           48
#define LANE_H               64   /* 6 * 64 = 384 -> 96 + 384 = 480 */
#define COL_W                120  /* 4 * 120 = 480 */
#define NUM_COLS             4u
#define STRING_STRIP_HALF_H  18   /* 36 px strip centered on string */
#define EXT_ONLINE_MS        6000 /* Mosaico #3 sends 2s keepalive */
#define EXT_STALE_CLEAR_MS   8000 /* Clear ext frets if Mosaico #3 goes silent */

/* RGB565 palette */
#define C_BG_HUD             0x10A2u  /* deep charcoal */
#define C_FRET_BAR_BG        0x18E3u  /* dark slate */
#define C_HUD_DIVIDER        0x39E7u  /* slate line */
#define C_BOARD_BG           0x20C2u  /* dark rosewood */
#define C_BOARD_ALT          0x2903u  /* subtle lane tint */
#define C_FRET_WIRE          0x7BEFu  /* bright brushed nickel */
#define C_NUT                0xFFDFu  /* ivory guitar nut (when capo == 0) */
#define C_INLAY              0xBDF7u  /* mother-of-pearl inlay dot */
#define C_WHITE              0xFFFFu
#define C_BLACK              0x0000u
#define C_GRAY               0x9CD3u
#define C_DIM                0x5AEBu
#define C_AMBER              0xFD20u
#define C_AMBER_BG           0x6200u
#define C_GREEN              0x07E8u
#define C_GREEN_BG           0x0320u
#define C_CYAN               0x07FFu
#define C_CYAN_BG            0x0249u
#define C_GOLD               0xFFE0u  /* strum flash */
#define C_PILL_OFF           0x2104u

static const uint16_t kStringIdleColor[AG_NUM_STRINGS] = {
    0xC4A5u,  /* E2 wound bronze */
    0xCCEAu,  /* A2 */
    0xD52Eu,  /* D3 */
    0xB596u,  /* G3 steel */
    0xCE59u,  /* B3 */
    0xDEFBu   /* E4 high steel */
};

static const uint16_t kStringHotColor[AG_NUM_STRINGS] = {
    0xF9A6u,  /* E2 coral red */
    0xFCA0u,  /* A2 orange */
    0xFFE0u,  /* D3 yellow */
    0x07ECu,  /* G3 emerald */
    0x07FFu,  /* B3 cyan */
    0xB81Fu   /* E4 violet */
};

static const int32_t kStringThickness[AG_NUM_STRINGS] = { 7, 6, 5, 4, 3, 2 };

/* ---- Pod buffers & state --------------------------------------------- */
static uint8_t req_buf[1024];
static char out_buf[1152];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
/* Scratch RGB565 buffer for single-call k32_display_blit of big HUD text */
static uint16_t g_blit_buf[112u * 20u];

static int32_t g_disp_w = DISP_W_DEFAULT;
static int32_t g_disp_h = DISP_H_DEFAULT;
static int32_t g_disp_ok = 0;
static int32_t g_touch_ok = 0;

/* Fretboard state (Mosaico #1 local Frets 1..4 + Mosaico #3 ext Frets 5..8 + Capo) */
static uint8_t g_calibrated = 1u;
static uint8_t g_capo_offset = 0u; /* 0, 4, or 8 */
static int8_t g_local_frets[AG_NUM_STRINGS]; /* 0 or 1..4 (or sim override) */
static int8_t g_ext_frets[AG_NUM_STRINGS];   /* 0 or 5..8 from airguitar.neckext */
static int8_t g_final_frets[AG_NUM_STRINGS]; /* merged + capo */
static int8_t g_sim_frets[AG_NUM_STRINGS];
static uint8_t g_sim_override = 0u;
static uint8_t g_sim_ext_override = 0u;
static uint8_t g_pressed_mask = 0u; /* bits 0..5 where final_frets[s] > 0 */
static uint8_t g_max_fret = 0u;     /* max(final_frets[0..5]) */
static uint32_t g_touch_count = 0u;
static k32_touch_point_t g_last_pts[5];
static uint8_t g_capo_tap_latched = 0u;

/* Telemetry, ext link, and strum flash state */
static uint32_t g_state_seq = 0u;
static uint32_t g_play_count = 0u;
static uint32_t g_ctrl_count = 0u;
static uint32_t g_ext_rx_count = 0u;
static uint32_t g_last_strum_seq = 0u;
static int64_t g_last_state_emit_ms = 0;
static int64_t g_last_ext_rx_ms = -100000;
static int64_t g_flash_until_ms = 0;
static uint8_t g_flash_mask = 0u;
static uint8_t g_pluck_flash_mask = 0u;

/* UI dirty tracking */
static uint8_t g_ui_inited = 0u;
static uint8_t g_ui_capo = 0xFFu;
static uint8_t g_ui_ext_on = 0xFFu;
static uint8_t g_ui_max_fret = 0xFFu;
static uint8_t g_ui_div_flash = 0xFFu;
static int8_t g_ui_local_frets[AG_NUM_STRINGS];
static int8_t g_ui_ext_frets[AG_NUM_STRINGS];
static uint8_t g_ui_flash_mask = 0u;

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

static void put_frets6(const int8_t f[AG_NUM_STRINGS]) {
    put_ch('[');
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        if (i > 0u) put_ch(',');
        put_i64((int64_t)f[i]);
    }
    put_ch(']');
}

static void log_out(void) {
    if (out_len > 0u) k32_log(out_buf, out_len);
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
        case '+': return 0x04E4u;
        case '-': return 0x00E0u;
        case 'N': return 0x7B6Du;
        case 'E': return 0x79E7u;
        case 'C': return 0x7927u;
        case 'K': return 0x5AEAu;
        case 'A': return 0x7BEAu;
        case 'P': return 0x7BE4u;
        case 'O': return 0x7B6Fu;
        case 'X': return 0x5AA5u;
        case 'T': return 0x7492u;
        case 'F': return 0x79E4u;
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

/* ---- Real-guitar fret merge (Mosaico #1 + Mosaico #3 + Capo) --------- */
static int recompute_final_frets(void) {
    uint8_t new_mask = 0u;
    uint8_t new_max = 0u;
    int changed = 0;

    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        int8_t raw = g_local_frets[s];
        if (g_ext_frets[s] > raw) raw = g_ext_frets[s];
        int8_t fin = 0;
        if (raw > 0) {
            int32_t f = (int32_t)raw + (int32_t)g_capo_offset;
            if (f > (int32_t)AG_MAX_FRET) f = (int32_t)AG_MAX_FRET;
            fin = (int8_t)f;
            new_mask |= (uint8_t)(1u << s);
            if ((uint8_t)fin > new_max) new_max = (uint8_t)fin;
        }
        if (fin != g_final_frets[s]) {
            g_final_frets[s] = fin;
            changed = 1;
        }
    }
    if (new_mask != g_pressed_mask) {
        g_pressed_mask = new_mask;
        changed = 1;
    }
    g_max_fret = new_max;
    return changed;
}

static uint8_t is_ext_online(int64_t now_ms) {
    if (g_sim_ext_override) return 1u;
    return (now_ms - g_last_ext_rx_ms) <= EXT_ONLINE_MS ? 1u : 0u;
}

/* ---- Display rendering (480x480 AMOLED, dirty-region updates) -------- */
static uint32_t string_lane(uint32_t idx) {
    return (AG_NUM_STRINGS - 1u) - idx;
}

static int32_t string_y_center(uint32_t idx) {
    return HUD_H + (LANE_H / 2) + (int32_t)string_lane(idx) * LANE_H;
}

static void draw_fret_wire_band(int32_t y0, int32_t h) {
    if (g_capo_offset == 0u) {
        (void)k32_display_rect(0, y0, 6, h, C_NUT);
    } else {
        (void)k32_display_rect(0, y0, 4, h, C_FRET_WIRE);
    }
    (void)k32_display_rect(118, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(238, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(358, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(476, y0, 4, h, C_FRET_WIRE);
}

static void draw_inlay_dots(void) {
    /* First clear potential inlay dot slots between string strips */
    int32_t cy_mid = HUD_H + 3 * LANE_H;
    int32_t cy_hi  = HUD_H + 2 * LANE_H;
    int32_t cy_lo  = HUD_H + 4 * LANE_H;
    for (uint32_t c = 0u; c < NUM_COLS; c++) {
        int32_t cx = (int32_t)c * COL_W + (COL_W / 2);
        /* Restore lane boundary background (lane 2=BG, lane 3=ALT, lane 1=ALT, lane 4=BG) */
        (void)k32_display_rect(cx - 8, cy_mid - 8, 16, 8, C_BOARD_BG);
        (void)k32_display_rect(cx - 8, cy_mid,     16, 8, C_BOARD_ALT);
        (void)k32_display_rect(cx - 8, cy_hi - 8,  16, 8, C_BOARD_ALT);
        (void)k32_display_rect(cx - 8, cy_hi,      16, 8, C_BOARD_BG);
        (void)k32_display_rect(cx - 8, cy_lo - 8,  16, 8, C_BOARD_ALT);
        (void)k32_display_rect(cx - 8, cy_lo,      16, 8, C_BOARD_BG);

        uint32_t f = 1u + c + (uint32_t)g_capo_offset;
        if (f == 3u || f == 5u || f == 7u || f == 9u || f == 15u || f == 17u) {
            (void)k32_display_rect(cx - 8, cy_mid - 8, 16, 16, C_INLAY);
        } else if (f == 12u) {
            (void)k32_display_rect(cx - 8, cy_hi - 8, 16, 16, C_INLAY);
            (void)k32_display_rect(cx - 8, cy_lo - 8, 16, 16, C_INLAY);
        }
    }
}

static void draw_fret_header_bar(void) {
    (void)k32_display_rect(0, FRET_BAR_Y0, g_disp_w, FRET_BAR_H, C_FRET_BAR_BG);
    (void)k32_display_rect(119, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    (void)k32_display_rect(239, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    (void)k32_display_rect(359, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    for (uint32_t c = 0u; c < NUM_COLS; c++) {
        uint32_t f = 1u + c + (uint32_t)g_capo_offset;
        char fstr[3];
        int32_t cx = (int32_t)c * COL_W + (COL_W / 2);
        if (f >= 10u) {
            fstr[0] = (char)('0' + (f / 10u));
            fstr[1] = (char)('0' + (f % 10u));
            fstr[2] = '\0';
            draw_big_str(cx - 14, FRET_BAR_Y0 + 14, fstr, 4, C_WHITE, C_FRET_BAR_BG);
        } else {
            fstr[0] = (char)('0' + f);
            fstr[1] = '\0';
            draw_big_str(cx - 6, FRET_BAR_Y0 + 14, fstr, 4, C_WHITE, C_FRET_BAR_BG);
        }
    }
}

static NOINLINE void draw_string_strip(uint32_t idx, int8_t local_f, int8_t ext_f, uint8_t flashing) {
    if (!g_disp_ok || idx >= AG_NUM_STRINGS) return;
    uint32_t lane = string_lane(idx);
    int32_t yc = string_y_center(idx);
    int32_t y0 = yc - STRING_STRIP_HALF_H;
    int32_t h  = STRING_STRIP_HALF_H * 2;
    uint16_t bg = (lane & 1u) ? C_BOARD_ALT : C_BOARD_BG;

    int8_t raw = local_f;
    if (ext_f > raw) raw = ext_f;
    uint8_t pressed = (raw > 0) ? 1u : 0u;
    uint8_t ext_wins = (ext_f > local_f && ext_f > 0) ? 1u : 0u;

    (void)k32_display_rect(0, y0, g_disp_w, h, bg);
    draw_fret_wire_band(y0, h);

    int32_t thick = kStringThickness[idx];
    uint16_t col = kStringIdleColor[idx];
    if (flashing) {
        col = C_GOLD;
        thick += 4;
    } else if (pressed) {
        col = kStringHotColor[idx];
        thick += 2;
    }
    (void)k32_display_rect(26, yc - (thick / 2), g_disp_w - 30, thick, col);

    const char* sname = ag_string_name(idx);
    uint16_t lfg = flashing ? C_GOLD : (pressed ? kStringHotColor[idx] : C_GRAY);
    (void)k32_display_text(7, yc - 4, sname, 2u, lfg, bg);

    /* Finger pad on Mosaico #1 column (Frets 1..4) */
    if (local_f >= 1 && local_f <= 4) {
        int32_t c = (int32_t)local_f - 1;
        int32_t cx = c * COL_W + (COL_W / 2);
        uint16_t pad = flashing ? C_GOLD : kStringHotColor[idx];
        uint32_t actual_f = (uint32_t)local_f + (uint32_t)g_capo_offset;
        if (actual_f > AG_MAX_FRET) actual_f = AG_MAX_FRET;
        (void)k32_display_rect(cx - 20, yc - 14, 40, 28, pad);
        char nbuf[5];
        uint32_t nlen = ag_note_name(idx, actual_f, nbuf);
        (void)k32_display_text(cx - (int32_t)(nlen * 3u), yc - 4, nbuf, nlen, C_BLACK, pad);
    }

    /* Right-edge badge when Mosaico #3 is fretting this string */
    if (ext_wins) {
        uint32_t actual_f = (uint32_t)ext_f + (uint32_t)g_capo_offset;
        if (actual_f > AG_MAX_FRET) actual_f = AG_MAX_FRET;
        uint16_t ebg = flashing ? C_GOLD : C_CYAN;
        (void)k32_display_rect(434, yc - 11, 38, 22, ebg);
        char nbuf[5];
        uint32_t nlen = ag_note_name(idx, actual_f, nbuf);
        (void)k32_display_text(453 - (int32_t)(nlen * 3u), yc - 4, nbuf, nlen, C_BLACK, ebg);
    }
}

static NOINLINE int draw_hud_step(int64_t now_ms, uint8_t force) {
    if (!g_disp_ok) return 0;
    uint8_t ext_on = is_ext_online(now_ms);

    if (force) {
        (void)k32_display_rect(0, 0, g_disp_w, FRET_BAR_Y0, C_BG_HUD);
        (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, C_HUD_DIVIDER);
        g_ui_div_flash = 0u;
    }

    /* 1. Capo changed (or boot): redraw NECK badge, CAPO pill, fret numbers, inlay dots */
    if (force || g_ui_capo != g_capo_offset) {
        /* Top-left NECK range badge */
        (void)k32_display_rect(6, 6, 154, 32, C_GREEN_BG);
        if (g_capo_offset == 0u)      draw_big_str(36, 14, "NECK 1-4", 3, C_GREEN, C_GREEN_BG);
        else if (g_capo_offset == 4u) draw_big_str(36, 14, "NECK 5-8", 3, C_GREEN, C_GREEN_BG);
        else                          draw_big_str(42, 14, "NECK 9+",  3, C_GREEN, C_GREEN_BG);

        /* Center tappable CAPO pill (x=166..314, y=6..38) */
        uint16_t cbg = (g_capo_offset > 0u) ? C_AMBER_BG : C_CYAN_BG;
        uint16_t cfg = (g_capo_offset > 0u) ? C_AMBER : C_CYAN;
        (void)k32_display_rect(166, 6, 148, 32, cbg);
        char cstr[8];
        cstr[0] = 'C'; cstr[1] = 'A'; cstr[2] = 'P'; cstr[3] = 'O';
        cstr[4] = ' '; cstr[5] = '+';
        cstr[6] = (char)('0' + (g_capo_offset % 10u));
        cstr[7] = '\0';
        draw_big_str(199, 14, cstr, 3, cfg, cbg);

        draw_fret_header_bar();
        if (!force) {
            draw_inlay_dots();
            /* Invalidate string strips so nut & note labels refresh */
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) g_ui_local_frets[s] = -1;
        }
        g_ui_capo = g_capo_offset;
        if (!force) return 1;
    }

    /* 2. Top-right EXT status badge (Mosaico #3 connected indicator) */
    if (force || g_ui_ext_on != ext_on) {
        uint16_t ebg = ext_on ? C_GREEN_BG : C_PILL_OFF;
        uint16_t efg = ext_on ? C_GREEN : C_DIM;
        (void)k32_display_rect(320, 6, 86, 32, ebg);
        draw_big_str(340, 17, ext_on ? "EXT ON" : "EXT --", 2, efg, ebg);
        g_ui_ext_on = ext_on;
        if (!force) return 1;
    }

    /* 3. Far-right active max fret readout (F00..F16) */
    if (force || g_ui_max_fret != g_max_fret) {
        (void)k32_display_rect(412, 6, 62, 32, C_BG_HUD);
        char fstr[4];
        fstr[0] = 'F';
        fstr[1] = (char)('0' + (g_max_fret / 10u));
        fstr[2] = (char)('0' + (g_max_fret % 10u));
        fstr[3] = '\0';
        draw_big_str(426, 14, fstr, 3, g_max_fret ? C_GOLD : C_GRAY, C_BG_HUD);
        g_ui_max_fret = g_max_fret;
        if (!force) return 1;
    }

    return 0;
}

static NOINLINE void draw_full_screen(int64_t now_ms) {
    if (!g_disp_ok) return;
    for (uint32_t lane = 0u; lane < AG_NUM_STRINGS; lane++) {
        int32_t ly0 = HUD_H + (int32_t)lane * LANE_H;
        uint16_t bg = (lane & 1u) ? C_BOARD_ALT : C_BOARD_BG;
        (void)k32_display_rect(0, ly0, g_disp_w, LANE_H, bg);
    }
    draw_fret_wire_band(HUD_H, g_disp_h - HUD_H);
    draw_inlay_dots();
    (void)draw_hud_step(now_ms, 1u);
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        draw_string_strip(s, g_local_frets[s], g_ext_frets[s], 0u);
        g_ui_local_frets[s] = g_local_frets[s];
        g_ui_ext_frets[s] = g_ext_frets[s];
    }
    g_ui_flash_mask = 0u;
    g_ui_inited = 1u;
}

/* Incremental display update: AT MOST ONE dirty strip or ONE dirty HUD widget
 * per k32_tick so call_mutex is never held > ~3-4 ms! */
static NOINLINE void update_display(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited) {
        draw_full_screen(now_ms);
        return;
    }

    uint8_t active_flash = (now_ms < g_flash_until_ms) ? g_flash_mask : 0u;
    uint8_t active_pluck = (now_ms < g_flash_until_ms) ? g_pluck_flash_mask : 0u;
    uint8_t div_flash = (active_flash || active_pluck) ? 1u : 0u;

    /* 1. Fast 1-rect gold divider flash on strum */
    if (div_flash != g_ui_div_flash) {
        (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, div_flash ? C_GOLD : C_HUD_DIVIDER);
        g_ui_div_flash = div_flash;
        return;
    }

    /* 2. At most ONE changed fretboard string strip per tick */
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        uint8_t bit = (uint8_t)(1u << s);
        uint8_t held = (g_final_frets[s] > 0) ? 1u : 0u;
        uint8_t now_f = ((held && (active_flash & bit)) || (active_pluck & bit)) ? 1u : 0u;
        uint8_t old_f = (g_ui_flash_mask & bit) ? 1u : 0u;
        if (g_local_frets[s] != g_ui_local_frets[s] ||
            g_ext_frets[s] != g_ui_ext_frets[s] ||
            now_f != old_f) {
            draw_string_strip(s, g_local_frets[s], g_ext_frets[s], now_f);
            g_ui_local_frets[s] = g_local_frets[s];
            g_ui_ext_frets[s] = g_ext_frets[s];
            if (now_f) g_ui_flash_mask |= bit; else g_ui_flash_mask &= (uint8_t)~bit;
            return;
        }
    }

    /* 3. At most ONE dirty HUD widget */
    (void)draw_hud_step(now_ms, 0u);
}

/* ---- Event emission & logging ---------------------------------------- */
static NOINLINE int32_t emit_state(int64_t now_ms) {
    ag_state_msg_t m;
    m.seq = ++g_state_seq;
    m.calibrated = g_calibrated;
    m.fret = g_max_fret;
    m.strings_mask = g_pressed_mask;
    m.x_mm = (int32_t)g_capo_offset * 25;
    m.t_mosaico_ms = now_ms;

    uint32_t n = ag_encode_state(ev_buf, sizeof(ev_buf), &m);
    if (n == 0u) return K32_ERR_TOOBIG;
    g_last_state_emit_ms = now_ms;
    return k32_event_emit(AG_TOPIC_STATE, AG_TOPIC_STATE_LEN, ev_buf, n);
}

static NOINLINE void log_frets_change(int64_t now_ms, const char* src) {
    out_len = 0u;
    put("airguitar-neck: "); put(src);
    put(" t_mos="); put_i64(now_ms);
    put(" capo="); put_u64(g_capo_offset);
    put(" f="); put_frets6(g_final_frets);
    put(" local="); put_frets6(g_local_frets);
    put(" ext="); put_frets6(g_ext_frets);
    put(" mask="); put_hex2(g_pressed_mask);
    log_out();
}

/* ---- 100 Hz 5-point touch polling (Frets 1..4 + CAPO HUD button) ----- */
static NOINLINE void poll_touch(int64_t now_ms) {
    int8_t next_local[AG_NUM_STRINGS];
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        next_local[s] = g_sim_override ? g_sim_frets[s] : 0;
    }
    uint32_t cnt = 0u;
    uint8_t capo_touched = 0u;

    if (g_touch_ok) {
        int32_t n = k32_touch_read(g_last_pts, 5u);
        if (n > 0) {
            g_sim_override = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) next_local[s] = 0;
            cnt = (uint32_t)n;
            if (cnt > 5u) cnt = 5u;
            for (uint32_t i = 0u; i < cnt; i++) {
                int32_t px = g_last_pts[i].x;
                int32_t py = g_last_pts[i].y;
                /* Top-center CAPO +0/+4/+8 pill */
                if (py < 44 && px >= 160 && px <= 320) {
                    capo_touched = 1u;
                    continue;
                }
                if (py < HUD_H || py >= g_disp_h) continue;
                int32_t lane = (py - HUD_H) / LANE_H;
                if (lane < 0) lane = 0;
                if (lane >= (int32_t)AG_NUM_STRINGS) lane = (int32_t)AG_NUM_STRINGS - 1;
                uint32_t s = (AG_NUM_STRINGS - 1u) - (uint32_t)lane;
                int32_t col = px / COL_W;
                if (col < 0) col = 0;
                if (col >= (int32_t)NUM_COLS) col = (int32_t)NUM_COLS - 1;
                int8_t fret = (int8_t)(1 + col); /* Frets 1..4 */
                if (fret > next_local[s]) next_local[s] = fret;
            }
        }
    }

    if (capo_touched) {
        if (!g_capo_tap_latched) {
            g_capo_tap_latched = 1u;
            g_capo_offset = (g_capo_offset == 0u) ? 4u : ((g_capo_offset == 4u) ? 8u : 0u);
            (void)recompute_final_frets();
            log_frets_change(now_ms, "capo");
            (void)emit_state(now_ms);
        }
    } else {
        g_capo_tap_latched = 0u;
    }

    if (g_sim_override) {
        cnt = 0u;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (next_local[s] > 0) cnt++;
        }
    }
    g_touch_count = cnt;

    /* Clear stale ext frets if Mosaico #3 disconnected (> 8 s silence) */
    int ext_cleared = 0;
    if (!g_sim_ext_override && (now_ms - g_last_ext_rx_ms) > EXT_STALE_CLEAR_MS) {
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (g_ext_frets[s] != 0) {
                g_ext_frets[s] = 0;
                ext_cleared = 1;
            }
        }
    }

    int local_changed = 0;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (next_local[s] != g_local_frets[s]) {
            g_local_frets[s] = next_local[s];
            local_changed = 1;
        }
    }

    if (local_changed || ext_cleared) {
        (void)recompute_final_frets();
        log_frets_change(now_ms, ext_cleared ? "ext_stale" : "touch");
        (void)emit_state(now_ms);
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

static int query_get_frets6(const char* q, const char* qend, const char* key, int8_t out[AG_NUM_STRINGS]) {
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
                for (uint32_t idx = 0u; idx < AG_NUM_STRINGS; idx++) {
                    int neg = 0;
                    if (v < amp && *v == '-') { neg = 1; v++; }
                    if (v >= amp || *v < '0' || *v > '9') return 0;
                    int32_t acc = 0;
                    while (v < amp && *v >= '0' && *v <= '9') {
                        acc = acc * 10 + (*v - '0');
                        v++;
                    }
                    int32_t val = neg ? -acc : acc;
                    if (val < 0) val = 0;
                    if (val > (int32_t)AG_MAX_FRET) val = (int32_t)AG_MAX_FRET;
                    out[idx] = (int8_t)val;
                    if (idx + 1u < AG_NUM_STRINGS) {
                        if (v >= amp || (*v != ',' && *v != '.')) return 0;
                        v++;
                    }
                }
                return 1;
            }
        }
        p = (amp < qend) ? amp + 1 : qend;
    }
    return 0;
}

static NOINLINE void build_status_json(int64_t now_ms) {
    char sbuf[32];
    ag_format_strings_mask(g_pressed_mask, sbuf, sizeof(sbuf));
    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"airguitar-neck\",\"mode\":\"8fret-dual\"");
    put(",\"calibrated\":"); put(g_calibrated ? "true" : "false");
    put(",\"capo\":"); put_u64(g_capo_offset);
    put(",\"fret\":"); put_u64(g_max_fret);
    put(",\"frets\":"); put_frets6(g_final_frets);
    put(",\"local_frets\":"); put_frets6(g_local_frets);
    put(",\"ext_frets\":"); put_frets6(g_ext_frets);
    put(",\"ext_online\":"); put(is_ext_online(now_ms) ? "true" : "false");
    put(",\"ext_rx\":"); put_u64(g_ext_rx_count);
    put(",\"strings_mask\":"); put_u64(g_pressed_mask);
    put(",\"strings\":\""); put(sbuf); put("\"");
    put(",\"touches\":"); put_u64(g_touch_count);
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
    g_calibrated = 1u;
    g_capo_offset = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        g_local_frets[s] = 0;
        g_ext_frets[s] = 0;
        g_final_frets[s] = 0;
        g_sim_frets[s] = 0;
        g_ui_local_frets[s] = -1;
        g_ui_ext_frets[s] = -1;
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
    g_touch_ok = (k32_touch_read(dummy, 1u) >= 0) ? 1 : 0;

    out_len = 0u;
    put("airguitar-neck: init 8fret-dual t_mos="); put_i64(now_ms);
    put(" disp="); put_i64(g_disp_w); put("x"); put_i64(g_disp_h);
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" touch_ok="); put_u64((uint32_t)g_touch_ok);
    log_out();

    if (g_disp_ok) {
        draw_full_screen(now_ms);
    }
    (void)emit_state(now_ms);
    return 0;
}

K32_EXPORT("k32_event") int32_t k32_event(uint32_t topic_ptr, uint32_t topic_len, uint32_t ptr, uint32_t len) {
    const char* topic = (const char*)(uintptr_t)topic_ptr;
    const char* data = (const char*)(uintptr_t)ptr;
    int64_t now_ms = k32_time_ms();

    /* 1. Extended fretboard (Mosaico #3 Frets 5..8) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_NECKEXT)) {
        ag_neckext_msg_t ext;
        if (!ag_decode_neckext(data, len, &ext)) return 0;
        g_ext_rx_count++;
        g_last_ext_rx_ms = now_ms;
        g_sim_ext_override = 0u;
        int ext_diff = 0;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            int8_t f = ext.frets[s];
            if (f < 0) f = 0;
            if (f > (int8_t)AG_MAX_FRET) f = (int8_t)AG_MAX_FRET;
            if (f != g_ext_frets[s]) {
                g_ext_frets[s] = f;
                ext_diff = 1;
            }
        }
        if (ext_diff) {
            (void)recompute_final_frets();
            log_frets_change(now_ms, "neckext");
            (void)emit_state(now_ms);
        }
        return 0;
    }

    /* 2. Control events (AtomS3 Lite / Mosaico #2 SET REF / RESET) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_CONTROL)) {
        ag_control_msg_t msg;
        if (!ag_decode_control(data, len, &msg)) return 0;
        g_ctrl_count++;
        g_calibrated = 1u;
        if (msg.action == AG_CTRL_RESET) {
            g_capo_offset = 0u;
            g_sim_override = 0u;
            g_sim_ext_override = 0u;
            (void)recompute_final_frets();
        }
        log_frets_change(now_ms, ag_ctrl_action_name(msg.action));
        (void)emit_state(now_ms);
        return 0;
    }

    /* 3. Strum / Pluck events (Mosaico #2 or AtomS3 Lite) — ZERO QSPI/I2C! */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_STRUM)) {
        ag_strum_msg_t strum;
        if (!ag_decode_strum(data, len, &strum)) return 0;
        g_last_strum_seq = strum.seq;

        uint8_t pm = (uint8_t)(strum.pluck_mask & AG_ALL_STRINGS_MASK);
        uint8_t active_mask = pm ? pm : (g_pressed_mask ? g_pressed_mask : AG_ALL_STRINGS_MASK);

        uint8_t max_active_fret = 0u;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if ((active_mask & (1u << s)) && g_final_frets[s] > (int8_t)max_active_fret) {
                max_active_fret = (uint8_t)g_final_frets[s];
            }
        }

        ag_play_msg_t play;
        play.seq = strum.seq;
        play.calibrated = g_calibrated;
        play.fret = max_active_fret;
        play.strings_mask = active_mask;
        play.x_mm = (int32_t)g_capo_offset * 25;
        play.t_atom_ms = strum.t_atom_ms;
        play.t_mosaico_ms = now_ms;
        play.has_frets = 1u;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            play.frets[s] = g_final_frets[s];
        }

        uint32_t n = ag_encode_play(ev_buf, sizeof(ev_buf), &play);
        int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_PLAY, AG_TOPIC_PLAY_LEN, ev_buf, n) : K32_ERR_TOOBIG;
        g_play_count++;

        /* Schedule visual strum flash for next k32_tick (zero QSPI in k32_event!) */
        if (pm != 0u) {
            g_pluck_flash_mask = pm;
            g_flash_mask = pm;
        } else {
            g_pluck_flash_mask = 0u;
            g_flash_mask = active_mask;
        }
        g_flash_until_ms = now_ms + 140;

        char sbuf[32];
        ag_format_strings_mask(play.strings_mask, sbuf, sizeof(sbuf));
        out_len = 0u;
        put("airguitar-neck: play t_mos="); put_i64(now_ms);
        put(" seq="); put_u64(play.seq);
        put(" fret="); put_u64(play.fret);
        put(" f="); put_frets6(play.frets);
        put(" mask="); put_hex2(play.strings_mask);
        put(" pm="); put_hex2(pm);
        put(" strings="); put(sbuf);
        put(" rc="); put_i64(rc);
        log_out();
        return 0;
    }

    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    poll_touch(now_ms);

    if ((now_ms - g_last_state_emit_ms) >= 1500) {
        (void)emit_state(now_ms);
    }

    update_display(now_ms);
    /* Return 1 for fast 10 ms (100 Hz) touch polling */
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
    if (path_starts_with(path, path_len, "/airguitar/neck")) {
        path += 15u; path_len -= 15u;
    } else if (path_starts_with(path, path_len, "/neck")) {
        path += 5u; path_len -= 5u;
    }
    if (path_len == 0u) { path = "/"; path_len = 1u; }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/calibrate") || path_eq(path, path_len, "/cal")) {
        g_calibrated = 1u;
        g_capo_offset = 0u;
        (void)recompute_final_frets();
        (void)emit_state(now_ms);
        build_status_json(now_ms);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/sim")) {
        int32_t v = 0;
        int8_t parsed[AG_NUM_STRINGS];
        int changed = 0;

        if (query_get_i32(q, uri_end, "clear", &v) && v != 0) {
            g_sim_override = 0u;
            g_sim_ext_override = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                g_sim_frets[s] = 0;
                g_local_frets[s] = 0;
                g_ext_frets[s] = 0;
            }
            changed = 1;
        }
        if (query_get_i32(q, uri_end, "capo", &v)) {
            if (v == 0 || v == 4 || v == 8) {
                g_capo_offset = (uint8_t)v;
                changed = 1;
            }
        }
        if (query_get_frets6(q, uri_end, "f", parsed)) {
            g_sim_override = 1u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                g_sim_frets[s] = parsed[s];
                g_local_frets[s] = parsed[s];
            }
            changed = 1;
        }
        if (query_get_frets6(q, uri_end, "ext", parsed)) {
            g_sim_ext_override = 1u;
            g_last_ext_rx_ms = now_ms;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                g_ext_frets[s] = parsed[s];
            }
            changed = 1;
        }
        /* Legacy single-fret + strings mask helper (?fret=5&strings=7) */
        int32_t lfret = -1, lmask = -1;
        if (query_get_i32(q, uri_end, "fret", &v)) lfret = v;
        if (query_get_i32(q, uri_end, "strings", &v)) lmask = v;
        else if (query_get_i32(q, uri_end, "mask", &v)) lmask = v;
        if (lfret >= 0 || lmask >= 0) {
            int8_t fv = (lfret >= 0) ? (int8_t)(lfret > (int32_t)AG_MAX_FRET ? (int32_t)AG_MAX_FRET : lfret) : 1;
            uint8_t mv = (lmask >= 0) ? (uint8_t)(lmask & AG_ALL_STRINGS_MASK) : AG_ALL_STRINGS_MASK;
            g_sim_override = 1u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                int8_t val = (mv & (1u << s)) ? fv : 0;
                g_sim_frets[s] = val;
                g_local_frets[s] = val;
            }
            changed = 1;
        }

        if (changed) {
            (void)recompute_final_frets();
            log_frets_change(now_ms, "sim");
            (void)emit_state(now_ms);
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
