/*
 * airguitar-neck-ext: ESP-Mosaico #3 (ESP32-S31) 480x480 AMOLED Extended Guitar
 * Fretboard pod (Frets 5, 6, 7, 8) for the 3-Mosaico real-chord kube32 guitar.
 *
 * Placed immediately to the right of Mosaico #1 (airguitar-neck, Frets 1-4),
 * forming a seamless 2-screen 8-fret (960x480) guitar fretboard with up to
 * 10 simultaneous fingers!
 *
 * Geometry matches airguitar-neck pixel-for-pixel (HUD_H=96, LANE_H=64, 6 strings
 * e B G D A E top-to-bottom: bit 5 = E4 top -> bit 0 = E2 bottom).
 *
 * Event bus (airguitar_proto.h):
 *   Publishes:  airguitar.neckext  ({"v":1,"inst":"neckext","seq":..,"f":[..],"t":..})
 *   Subscribes: airguitar.play, airguitar.strum, airguitar.state
 *               (visual string flash & held-string continuation; zero QSPI in k32_event)
 *
 * HTTP endpoints (port 7000; accepts /status or /neck-ext/status):
 *   GET  / or /status
 *   POST /sim?f=0,0,5,7,5,0   (?clear=1 to release sim override)
 */
#include "k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

/* ---- Display layout (480x480 AMOLED, RGB565, aligned with Mosaico #1) - */
#define DISP_W_DEFAULT       480
#define DISP_H_DEFAULT       480
#define HUD_H                96
#define FRET_BAR_Y0          44
#define FRET_BAR_H           48
#define LANE_H               64   /* 6 * 64 = 384 -> 96 + 384 = 480 */
#define COL_W                120  /* 4 * 120 = 480 */
#define NUM_COLS             4u
#define STRING_STRIP_HALF_H  18   /* 36 px strip centered on string (never hits inlay dots) */

/* RGB565 palette (matching Mosaico #1) */
#define C_BG_HUD             0x10A2u  /* deep charcoal */
#define C_FRET_BAR_BG        0x18E3u  /* dark slate */
#define C_HUD_DIVIDER        0x39E7u  /* slate line */
#define C_BOARD_BG           0x20C2u  /* dark rosewood */
#define C_BOARD_ALT          0x2903u  /* subtle lane tint */
#define C_FRET_WIRE          0x7BEFu  /* bright brushed nickel */
#define C_INLAY              0xBDF7u  /* mother-of-pearl inlay dot */
#define C_WHITE              0xFFFFu
#define C_BLACK              0x0000u
#define C_GRAY               0x9CD3u
#define C_DIM                0x5AEBu
#define C_GREEN              0x07E8u
#define C_GREEN_BG           0x0320u
#define C_CYAN               0x07FFu
#define C_CYAN_BG            0x0249u
#define C_GOLD               0xFFE0u  /* play flash */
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
static char out_buf[1024];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 16u];
/* Scratch RGB565 buffer for single-call k32_display_blit of big HUD text */
static uint16_t g_blit_buf[112u * 20u];

static int32_t g_disp_w = DISP_W_DEFAULT;
static int32_t g_disp_h = DISP_H_DEFAULT;
static int32_t g_disp_ok = 0;
static int32_t g_touch_ok = 0;

static uint8_t g_base_fret = 5u;
static int8_t g_ext_frets[AG_NUM_STRINGS];
static int8_t g_sim_frets[AG_NUM_STRINGS];
static uint8_t g_sim_override = 0u;
static uint8_t g_active_mask = 0u;
static uint32_t g_touch_count = 0u;
static k32_touch_point_t g_last_pts[5];

static uint32_t g_ext_seq = 0u;
static uint32_t g_play_rx = 0u;
static uint32_t g_strum_rx = 0u;
static uint32_t g_state_rx = 0u;
static int64_t g_last_emit_ms = 0;
static int64_t g_flash_until_ms[AG_NUM_STRINGS];
static uint8_t g_neck1_mask = 0u;
static int64_t g_neck1_state_ms = 0;

/* UI dirty tracking */
static uint8_t g_ui_inited = 0u;
static int8_t g_ui_frets[AG_NUM_STRINGS];
static uint8_t g_ui_neck1_mask = 0u;
static uint8_t g_ui_flash_mask = 0u;
static uint8_t g_ui_div_flash = 0xFFu;
static uint8_t g_ui_badge_on = 0xFFu;
static uint8_t g_ui_max_fret = 0xFFu;
static uint8_t g_ui_pill_mask = 0xFFu;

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
        case 'F': return 0x79E4u;
        case 'O': return 0x7B6Fu;
        case 'P': return 0x7BE4u;
        case 'X': return 0x5AA5u;
        case 'T': return 0x7492u;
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

/* ---- Fretboard geometry & rendering (inverted Y: top=E4, bottom=E2) -- */
static uint32_t string_lane(uint32_t idx) {
    return (AG_NUM_STRINGS - 1u) - idx;
}

static int32_t string_y_center(uint32_t idx) {
    return HUD_H + (LANE_H / 2) + (int32_t)string_lane(idx) * LANE_H;
}

static void draw_inlay_dots(void) {
    for (uint32_t c = 0u; c < NUM_COLS; c++) {
        uint32_t f = (uint32_t)g_base_fret + c;
        int32_t cx = (int32_t)c * COL_W + (COL_W / 2);
        if (f == 3u || f == 5u || f == 7u || f == 9u || f == 15u || f == 17u) {
            int32_t cy = HUD_H + 3 * LANE_H;
            (void)k32_display_rect(cx - 8, cy - 8, 16, 16, C_INLAY);
        } else if (f == 12u) {
            int32_t cy1 = HUD_H + 2 * LANE_H;
            int32_t cy2 = HUD_H + 4 * LANE_H;
            (void)k32_display_rect(cx - 8, cy1 - 8, 16, 16, C_INLAY);
            (void)k32_display_rect(cx - 8, cy2 - 8, 16, 16, C_INLAY);
        }
    }
}

static void draw_fret_wire_band(int32_t y0, int32_t h) {
    (void)k32_display_rect(0, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(118, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(238, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(358, y0, 4, h, C_FRET_WIRE);
    (void)k32_display_rect(476, y0, 4, h, C_FRET_WIRE);
}

static NOINLINE void draw_string_strip(uint32_t idx, int8_t fret, uint8_t neck1_held, uint8_t flashing) {
    if (!g_disp_ok || idx >= AG_NUM_STRINGS) return;
    uint32_t lane = string_lane(idx);
    int32_t yc = string_y_center(idx);
    int32_t y0 = yc - STRING_STRIP_HALF_H;
    int32_t h  = STRING_STRIP_HALF_H * 2;
    uint16_t bg = (lane & 1u) ? C_BOARD_ALT : C_BOARD_BG;
    uint8_t pressed = (fret > 0) ? 1u : 0u;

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
    } else if (neck1_held) {
        col = kStringHotColor[idx];
        thick += 1;
    }
    (void)k32_display_rect(24, yc - (thick / 2), g_disp_w - 28, thick, col);

    const char* sname = ag_string_name(idx);
    uint16_t lfg = flashing ? C_GOLD : ((pressed || neck1_held) ? kStringHotColor[idx] : C_GRAY);
    (void)k32_display_text(5, yc - 4, sname, 2u, lfg, bg);

    if (pressed && fret >= (int8_t)g_base_fret && fret < (int8_t)(g_base_fret + NUM_COLS)) {
        int32_t c = (int32_t)fret - (int32_t)g_base_fret;
        int32_t cx = c * COL_W + (COL_W / 2);
        uint16_t pad = flashing ? C_GOLD : kStringHotColor[idx];
        (void)k32_display_rect(cx - 20, yc - 14, 40, 28, pad);
        char nbuf[5];
        uint32_t nlen = ag_note_name(idx, (uint32_t)fret, nbuf);
        (void)k32_display_text(cx - (int32_t)(nlen * 3u), yc - 4, nbuf, nlen, C_BLACK, pad);
    }
}

static void draw_fret_header_bar(void) {
    (void)k32_display_rect(0, FRET_BAR_Y0, g_disp_w, FRET_BAR_H, C_FRET_BAR_BG);
    (void)k32_display_rect(119, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    (void)k32_display_rect(239, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    (void)k32_display_rect(359, FRET_BAR_Y0, 2, FRET_BAR_H, C_HUD_DIVIDER);
    for (uint32_t c = 0u; c < NUM_COLS; c++) {
        uint32_t f = (uint32_t)g_base_fret + c;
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

static uint8_t compute_max_fret(void) {
    uint8_t mf = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (g_ext_frets[s] > (int8_t)mf) mf = (uint8_t)g_ext_frets[s];
    }
    return mf;
}

static void draw_string_pills(uint8_t mask, uint8_t force) {
    uint8_t diff = force ? AG_ALL_STRINGS_MASK : (uint8_t)((mask ^ g_ui_pill_mask) & AG_ALL_STRINGS_MASK);
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        if (!(diff & (1u << i))) continue;
        int32_t px = 326 + (int32_t)i * 25;
        uint8_t on = (mask & (1u << i)) ? 1u : 0u;
        uint16_t bg = on ? kStringHotColor[i] : C_PILL_OFF;
        uint16_t fg = on ? C_BLACK : C_GRAY;
        (void)k32_display_rect(px, 8, 22, 28, bg);
        char ch[2];
        ch[0] = ag_string_short(i);
        ch[1] = '\0';
        (void)k32_display_text(px + 8, 18, ch, 1u, fg, bg);
    }
    g_ui_pill_mask = mask;
}

static NOINLINE int draw_hud_step(uint8_t force, uint8_t pill_mask) {
    if (!g_disp_ok) return 0;
    uint8_t badge_on = (g_active_mask != 0u) ? 1u : 0u;
    uint8_t mf = compute_max_fret();

    if (force) {
        (void)k32_display_rect(0, 0, g_disp_w, FRET_BAR_Y0, C_BG_HUD);
        draw_fret_header_bar();
        (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, C_HUD_DIVIDER);
        g_ui_div_flash = 0u;
    }

    /* 1. Top-left NECK 5-8 badge */
    if (force || g_ui_badge_on != badge_on) {
        uint16_t pbg = badge_on ? C_GREEN_BG : C_CYAN_BG;
        uint16_t pfg = badge_on ? C_GREEN : C_CYAN;
        (void)k32_display_rect(8, 6, 162, 32, pbg);
        char lbl[9];
        lbl[0] = 'N'; lbl[1] = 'E'; lbl[2] = 'C'; lbl[3] = 'K'; lbl[4] = ' ';
        lbl[5] = (char)('0' + (g_base_fret % 10u));
        lbl[6] = '-';
        lbl[7] = (char)('0' + ((g_base_fret + 3u) % 10u));
        lbl[8] = '\0';
        draw_big_str(42, 14, lbl, 3, pfg, pbg);
        g_ui_badge_on = badge_on;
        if (!force) return 1;
    }

    /* 2. Top-center max active ext fret */
    if (force || g_ui_max_fret != mf) {
        (void)k32_display_rect(178, 6, 140, 32, C_BG_HUD);
        if (mf > 0u) {
            char fstr[5];
            fstr[0] = 'F'; fstr[1] = ' ';
            fstr[2] = (char)('0' + (mf / 10u));
            fstr[3] = (char)('0' + (mf % 10u));
            fstr[4] = '\0';
            draw_big_str(218, 12, fstr, 4, C_GOLD, C_BG_HUD);
        } else {
            draw_big_str(225, 14, "OPEN", 3, C_DIM, C_BG_HUD);
        }
        g_ui_max_fret = mf;
        if (!force) return 1;
    }

    /* 3. Top-right 6 string indicator pills (ext + neck1 held + active flash) */
    if (force || g_ui_pill_mask != pill_mask) {
        draw_string_pills(pill_mask, force);
        if (!force) return 1;
    }

    return 0;
}

static NOINLINE void draw_full_screen(void) {
    if (!g_disp_ok) return;
    for (uint32_t lane = 0u; lane < AG_NUM_STRINGS; lane++) {
        int32_t ly0 = HUD_H + (int32_t)lane * LANE_H;
        uint16_t bg = (lane & 1u) ? C_BOARD_ALT : C_BOARD_BG;
        (void)k32_display_rect(0, ly0, g_disp_w, LANE_H, bg);
    }
    draw_fret_wire_band(HUD_H, g_disp_h - HUD_H);
    draw_inlay_dots();
    (void)draw_hud_step(1u, g_active_mask);
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        draw_string_strip(s, g_ext_frets[s], 0u, 0u);
        g_ui_frets[s] = g_ext_frets[s];
    }
    g_ui_neck1_mask = 0u;
    g_ui_flash_mask = 0u;
    g_ui_inited = 1u;
}

/* Incremental display update: AT MOST TWO dirty strips or ONE dirty HUD widget
 * per k32_tick so call_mutex stays crisp while full-neck strum flashes pop! */
static NOINLINE void update_display(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited) {
        draw_full_screen();
        return;
    }

    uint8_t active_flash = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (now_ms < g_flash_until_ms[s]) active_flash |= (uint8_t)(1u << s);
    }
    uint8_t neck1_mask = (g_neck1_state_ms > 0 && (now_ms - g_neck1_state_ms) <= 3000) ? g_neck1_mask : 0u;
    uint8_t div_flash = active_flash ? 1u : 0u;

    /* 1. Fast 1-rect gold divider flash on strum/play */
    if (div_flash != g_ui_div_flash) {
        (void)k32_display_rect(0, HUD_H - 3, g_disp_w, 3, div_flash ? C_GOLD : C_HUD_DIVIDER);
        g_ui_div_flash = div_flash;
    }

    /* 2. Up to TWO changed string strips per tick (flashes EVERY plucked/strummed string!) */
    uint32_t strips_drawn = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        uint8_t bit = (uint8_t)(1u << s);
        uint8_t now_f = (active_flash & bit) ? 1u : 0u;
        uint8_t old_f = (g_ui_flash_mask & bit) ? 1u : 0u;
        uint8_t now_n1 = (neck1_mask & bit) ? 1u : 0u;
        uint8_t old_n1 = (g_ui_neck1_mask & bit) ? 1u : 0u;
        if (g_ext_frets[s] != g_ui_frets[s] || now_f != old_f || now_n1 != old_n1) {
            draw_string_strip(s, g_ext_frets[s], now_n1, now_f);
            g_ui_frets[s] = g_ext_frets[s];
            if (now_f) g_ui_flash_mask |= bit; else g_ui_flash_mask &= (uint8_t)~bit;
            if (now_n1) g_ui_neck1_mask |= bit; else g_ui_neck1_mask &= (uint8_t)~bit;
            if (++strips_drawn >= 2u) return;
        }
    }
    if (strips_drawn > 0u) return;

    /* 3. At most ONE dirty HUD widget */
    uint8_t pill_mask = (uint8_t)((g_active_mask | neck1_mask | active_flash) & AG_ALL_STRINGS_MASK);
    (void)draw_hud_step(0u, pill_mask);
}

/* ---- Emit airguitar.neckext & logging -------------------------------- */
static uint8_t frets_to_mask(const int8_t f[AG_NUM_STRINGS]) {
    uint8_t m = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (f[s] > 0) m |= (uint8_t)(1u << s);
    }
    return m;
}

static NOINLINE int32_t emit_neckext(int64_t now_ms, int do_log) {
    ag_neckext_msg_t msg;
    msg.seq = ++g_ext_seq;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) msg.frets[s] = g_ext_frets[s];
    msg.t_ext_ms = now_ms;

    uint32_t n = ag_encode_neckext(ev_buf, sizeof(ev_buf), &msg);
    if (n == 0u) return K32_ERR_TOOBIG;
    g_last_emit_ms = now_ms;
    int32_t rc = k32_event_emit(AG_TOPIC_NECKEXT, AG_TOPIC_NECKEXT_LEN, ev_buf, n);

    if (do_log) {
        out_len = 0u;
        put("airguitar-neck-ext: ext t_ext="); put_i64(now_ms);
        put(" seq="); put_u64(msg.seq);
        put(" f="); put_frets6(g_ext_frets);
        put(" touches="); put_u64(g_touch_count);
        put(" rc="); put_i64(rc);
        log_out();
    }
    return rc;
}

/* ---- 100 Hz 5-point touch polling -> Frets 5..8 ---------------------- */
static NOINLINE void poll_touch(int64_t now_ms) {
    int8_t next_frets[AG_NUM_STRINGS];
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        next_frets[s] = g_sim_override ? g_sim_frets[s] : 0;
    }
    uint32_t cnt = 0u;

    if (g_touch_ok) {
        int32_t n = k32_touch_read(g_last_pts, 5u);
        if (n > 0) {
            g_sim_override = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) next_frets[s] = 0;
            cnt = (uint32_t)n;
            if (cnt > 5u) cnt = 5u;
            for (uint32_t i = 0u; i < cnt; i++) {
                int32_t px = g_last_pts[i].x;
                int32_t py = g_last_pts[i].y;
                if (py < HUD_H || py >= g_disp_h) continue;
                int32_t lane = (py - HUD_H) / LANE_H;
                if (lane < 0) lane = 0;
                if (lane >= (int32_t)AG_NUM_STRINGS) lane = (int32_t)AG_NUM_STRINGS - 1;
                uint32_t s = (AG_NUM_STRINGS - 1u) - (uint32_t)lane;
                int32_t col = px / COL_W;
                if (col < 0) col = 0;
                if (col >= (int32_t)NUM_COLS) col = (int32_t)NUM_COLS - 1;
                int8_t fret = (int8_t)(g_base_fret + (uint8_t)col);
                /* Real guitar physics: highest pressed fret wins on each string */
                if (fret > next_frets[s]) next_frets[s] = fret;
            }
        }
    }

    if (g_sim_override) {
        cnt = 0u;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (next_frets[s] > 0) cnt++;
        }
    }

    g_touch_count = cnt;

    int changed = 0;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (next_frets[s] != g_ext_frets[s]) {
            g_ext_frets[s] = next_frets[s];
            changed = 1;
        }
    }
    g_active_mask = frets_to_mask(g_ext_frets);

    if (changed) {
        (void)emit_neckext(now_ms, 1);
    } else if ((now_ms - g_last_emit_ms) >= 2000) {
        /* 2 s keepalive so Mosaico #1 shows EXT ON and stays synced */
        (void)emit_neckext(now_ms, 0);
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

/* Parse ?f=0,0,5,7,5,0 (6 comma-separated ints clamped 0..AG_MAX_FRET) */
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
    ag_format_strings_mask(g_active_mask, sbuf, sizeof(sbuf));
    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"airguitar-neck-ext\"");
    put(",\"base_fret\":"); put_u64(g_base_fret);
    put(",\"frets\":"); put_frets6(g_ext_frets);
    put(",\"mask\":"); put_u64(g_active_mask);
    put(",\"strings\":\""); put(sbuf); put("\"");
    put(",\"touches\":"); put_u64(g_touch_count);
    put(",\"sim\":"); put(g_sim_override ? "true" : "false");
    put(",\"seq\":"); put_u64(g_ext_seq);
    put(",\"play_rx\":"); put_u64(g_play_rx);
    put(",\"strum_rx\":"); put_u64(g_strum_rx);
    put(",\"state_rx\":"); put_u64(g_state_rx);
    put(",\"neck1_mask\":"); put_u64(g_neck1_mask);
    put(",\"disp_ok\":"); put(g_disp_ok ? "true" : "false");
    put(",\"touch_ok\":"); put(g_touch_ok ? "true" : "false");
    put(",\"t_ext\":"); put_i64(now_ms);
    put("}\n");
}

/* ---- Guest exports --------------------------------------------------- */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(req_buf) ? (uint32_t)(uintptr_t)req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    int64_t now_ms = k32_time_ms();
    int32_t bf = env_int("BASE_FRET", 5);
    if (bf < 1) bf = 5;
    if (bf > 16) bf = 16;
    g_base_fret = (uint8_t)bf;

    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        g_ext_frets[s] = 0;
        g_sim_frets[s] = 0;
        g_ui_frets[s] = -1;
        g_flash_until_ms[s] = 0;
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
    put("airguitar-neck-ext: init t_ext="); put_i64(now_ms);
    put(" disp="); put_i64(g_disp_w); put("x"); put_i64(g_disp_h);
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" touch_ok="); put_u64((uint32_t)g_touch_ok);
    put(" base_fret="); put_u64(g_base_fret);
    log_out();

    if (g_disp_ok) {
        draw_full_screen();
    }
    (void)emit_neckext(now_ms, 0);
    return 0;
}

static inline void schedule_string_flash(uint8_t mask, int64_t now_ms) {
    uint8_t bits = mask ? (uint8_t)(mask & AG_ALL_STRINGS_MASK) : AG_ALL_STRINGS_MASK;
    int64_t until = now_ms + 180;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (bits & (1u << s)) g_flash_until_ms[s] = until;
    }
}

K32_EXPORT("k32_event") int32_t k32_event(uint32_t topic_ptr, uint32_t topic_len, uint32_t ptr, uint32_t len) {
    const char* topic = (const char*)(uintptr_t)topic_ptr;
    const char* data = (const char*)(uintptr_t)ptr;
    int64_t now_ms = k32_time_ms();

    /* ZERO QSPI calls inside k32_event: defer all flashes/highlights to k32_tick! */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_PLAY)) {
        ag_play_msg_t play;
        if (!ag_decode_play(data, len, &play)) return 0;
        g_play_rx++;
        schedule_string_flash(play.strings_mask, now_ms);
    } else if (ag_topic_eq(topic, topic_len, AG_TOPIC_STRUM)) {
        ag_strum_msg_t strum;
        if (!ag_decode_strum(data, len, &strum)) return 0;
        g_strum_rx++;
        schedule_string_flash(strum.pluck_mask, now_ms);
    } else if (ag_topic_eq(topic, topic_len, AG_TOPIC_STATE)) {
        ag_state_msg_t st;
        if (!ag_decode_state(data, len, &st)) return 0;
        g_state_rx++;
        g_neck1_mask = (uint8_t)(st.strings_mask & AG_ALL_STRINGS_MASK);
        g_neck1_state_ms = now_ms;
    }
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    poll_touch(now_ms);
    update_display(now_ms);
    /* Return 1 for 10 ms (100 Hz) touch polling */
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
    if (path_starts_with(path, path_len, "/airguitar/neck-ext")) {
        path += 19u; path_len -= 19u;
    } else if (path_starts_with(path, path_len, "/neck-ext")) {
        path += 9u; path_len -= 9u;
    }
    if (path_len == 0u) { path = "/"; path_len = 1u; }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/sim")) {
        int32_t v = 0;
        int8_t parsed[AG_NUM_STRINGS];
        if (query_get_i32(q, uri_end, "clear", &v) && v != 0) {
            g_sim_override = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                g_sim_frets[s] = 0;
                g_ext_frets[s] = 0;
            }
            g_active_mask = 0u;
            (void)emit_neckext(now_ms, 1);
        } else if (query_get_frets6(q, uri_end, "f", parsed)) {
            g_sim_override = 1u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                g_sim_frets[s] = parsed[s];
                g_ext_frets[s] = parsed[s];
            }
            g_active_mask = frets_to_mask(g_ext_frets);
            (void)emit_neckext(now_ms, 1);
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
    put("{\"ok\":false,\"error\":\"GET /status, POST /sim?f=0,0,5,7,5,0\"}\n");
    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write(out_buf, out_len);
    k32_resp_end();
    return 404;
}
