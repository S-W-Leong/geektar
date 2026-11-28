/*
 * geektar-keys: M5Stack Cardputer 2-octave live keyboard Wasm pod.
 *
 * Built for Cardputer's 80 KiB internal RAM pool (no PSRAM):
 *   - 4 KiB linear memory cap, 512 B Wasm C stack, zero floats / zero libc.
 *   - Hardware: ST7789 240x135 display (DISPLAY), matrix keyboard (KEYBOARD),
 *     and cluster event bus (CHANNEL_IPC).
 *
 * Controls:
 *   - Lower octave (base..base+12, default C3..C4): z s x d c v g b h n j m ,
 *   - Upper octave (base+12..base+24, default C4..C5): q 2 w 3 e r 5 t 6 y 7 u i
 *   - Octave shift: '-' / '[' down, '=' / '+' / ']' up (C2..C6)
 *   - Tone preset:  Tab or '0' cycles 0=E-PIANO, 1=SYNTH, 2=ORGAN
 *   - Velocity:     Space or '1' toggles loud (100) / soft (70)
 *
 * Emits: airguitar.keys via pods/common/airguitar_proto.h
 * HTTP (port 7000): GET /status, POST /note?midi=60&vel=90&preset=0&dur=550
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

/* ---- Cardputer ST7789 240x135 layout & RGB565 palette ---------------- */
#define DISP_W          240
#define DISP_H          135
#define HDR_H           44
#define KB_Y0           45
#define KB_H            89
#define WHITE_W         16   /* 15 white keys * 16 = 240 px exact (2 octaves + top C) */
#define BLACK_W         10
#define BLACK_H         52
#define FLASH_MS        220

#define C_BG            0x0841u
#define C_HDR_BG        0x10A2u
#define C_DIV           0x39E7u
#define C_WHITE         0xFFFFu
#define C_KEY_BORDER    0x4208u
#define C_BLACK         0x1082u
#define C_BLACK_HI      0xF81Fu
#define C_WHITE_HI      0x07FFu
#define C_GRAY          0x9CD3u
#define C_CYAN          0x07FFu
#define C_MAGENTA       0xF81Fu
#define C_AMBER         0xFD20u
#define C_GREEN         0x07E8u

/* ---- Compact static buffers (well under 4 KiB total linear RAM) ------ */
static uint8_t req_buf[512];
static char out_buf[512];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 8u];

static uint32_t g_seq = 0u;
static uint8_t  g_base_midi = 48u;   /* C3 (lower=C3..C4, upper=C4..C5) */
static uint8_t  g_preset = AG_KEYS_PRESET_EPIANO;
static uint8_t  g_vel = 90u;
static uint8_t  g_loud = 1u;
static uint8_t  g_last_midi = 60u;
static uint8_t  g_have_note = 0u;
static int32_t  g_disp_ok = 0;

/* Visual highlight state (key index 0..24 relative to base_midi, or -1) */
static int8_t   g_active_rel = -1;
static int8_t   g_drawn_rel = -2;
static int64_t  g_active_until = 0;
static uint8_t  g_ui_inited = 0u;
static uint8_t  g_hdr_dirty = 1u;

/* Map semitone (0..11) -> white key index within octave (0..6), or -1 if black */
static const int8_t kSemiToWhite[12] = { 0, -1, 1, -1, 2, 3, -1, 4, -1, 5, -1, 6 };
/* Map black key semitone (1,3,6,8,10) -> left white key offset within octave */
static const int8_t kSemiToBlackLeft[12] = { -1, 0, -1, 1, -1, -1, 3, -1, 4, -1, 5, -1 };

/* ---- Freestanding text helpers --------------------------------------- */
static uint32_t slen(const char* s) { uint32_t n = 0u; while (s[n]) n++; return n; }
static void put_ch(char c) { if (out_len < sizeof(out_buf)) out_buf[out_len++] = c; }
static void put_n(const char* s, uint32_t n) { while (n-- && out_len < sizeof(out_buf)) out_buf[out_len++] = *s++; }
static void put(const char* s) { put_n(s, slen(s)); }
static void put_u64(uint64_t v) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (n > 0) put_ch(t[--n]);
}
static void put_i64(int64_t v) {
    if (v < 0) { put_ch('-'); put_u64((uint64_t)(-(v + 1)) + 1u); }
    else put_u64((uint64_t)v);
}
static void log_out(void) { if (out_len > 0u) k32_log(out_buf, out_len); }

static uint16_t preset_color(uint8_t p) {
    if (p == AG_KEYS_PRESET_SYNTH) return C_MAGENTA;
    if (p == AG_KEYS_PRESET_ORGAN) return C_AMBER;
    return C_CYAN;
}

static const char* preset_label(uint8_t p) {
    if (p == AG_KEYS_PRESET_SYNTH) return "SYNTH  ";
    if (p == AG_KEYS_PRESET_ORGAN) return "ORGAN  ";
    return "E-PIANO";
}

/* ---- ST7789 240x135 piano UI (dirty-region redraws) ------------------ */
static NOINLINE void draw_black_key(int32_t oct, int32_t semi, uint8_t hi) {
    int8_t lw = kSemiToBlackLeft[semi];
    if (lw < 0) return;
    int32_t x = (oct * 7 + lw + 1) * WHITE_W - (BLACK_W / 2);
    uint16_t col = hi ? C_BLACK_HI : C_BLACK;
    (void)k32_display_rect(x, KB_Y0, BLACK_W, BLACK_H, col);
    if (!hi) (void)k32_display_rect(x + 1, KB_Y0 + BLACK_H - 3, BLACK_W - 2, 2, 0x3186u);
}

static NOINLINE void draw_white_key(int32_t widx, uint8_t hi) {
    int32_t x = widx * WHITE_W;
    uint16_t col = hi ? C_WHITE_HI : C_WHITE;
    (void)k32_display_rect(x, KB_Y0, WHITE_W - 1, KB_H, col);
    (void)k32_display_rect(x + WHITE_W - 1, KB_Y0, 1, KB_H, C_KEY_BORDER);
}

/* Redraw a single relative key (0..24) cleanly without full-screen flicker */
static NOINLINE void draw_rel_key(int8_t rel, uint8_t hi) {
    if (!g_disp_ok || rel < 0 || rel > 24) return;
    int32_t oct = rel / 12;
    int32_t semi = rel % 12;
    if (rel == 24) {
        draw_white_key(14, hi);
        return;
    }
    int8_t w = kSemiToWhite[semi];
    if (w >= 0) {
        draw_white_key(oct * 7 + w, hi);
        /* Restore adjacent black keys overlapping this white key */
        if (semi > 0 && kSemiToBlackLeft[semi - 1] >= 0) {
            draw_black_key(oct, semi - 1, (g_active_rel == rel - 1) ? 1u : 0u);
        }
        if (semi < 11 && kSemiToBlackLeft[semi + 1] >= 0) {
            draw_black_key(oct, semi + 1, (g_active_rel == rel + 1) ? 1u : 0u);
        }
    } else {
        draw_black_key(oct, semi, hi);
    }
}

static NOINLINE void draw_header(void) {
    if (!g_disp_ok) return;
    (void)k32_display_rect(0, 0, DISP_W, HDR_H, C_HDR_BG);
    (void)k32_display_rect(0, HDR_H, DISP_W, 1, C_DIV);

    /* Line 1: Title + preset pill */
    (void)k32_display_text(6, 4, "GEEKTAR KEYS", 12u, C_WHITE, C_HDR_BG);
    uint16_t pc = preset_color(g_preset);
    (void)k32_display_rect(180, 2, 56, 12, pc);
    (void)k32_display_text(184, 4, preset_label(g_preset), 7u, 0x0000u, pc);

    /* Line 2: Octave range, velocity, last note */
    char lo[5], hi[5], note[5];
    ag_midi_note_name(g_base_midi, lo);
    ag_midi_note_name((uint32_t)g_base_midi + 24u, hi);
    if (g_have_note) ag_midi_note_name(g_last_midi, note);
    else { note[0] = '-'; note[1] = '-'; note[2] = '\0'; }

    out_len = 0u;
    put("OCT:"); put(lo); put("-"); put(hi);
    put("  V:"); put_u64(g_vel);
    put("  NOTE:"); put(note);
    while (out_len < 38u) put_ch(' ');
    (void)k32_display_text(6, 18, out_buf, 38u, C_GREEN, C_HDR_BG);

    /* Line 3: Compact control legend */
    (void)k32_display_text(6, 32, "Z-M/Q-I:PLAY TAB:TONE -/+:OCT SPC:VEL", 37u, C_GRAY, C_HDR_BG);
    g_hdr_dirty = 0u;
}

static NOINLINE void draw_full_ui(void) {
    if (!g_disp_ok) return;
    draw_header();
    for (int32_t w = 0; w < 15; w++) draw_white_key(w, 0u);
    for (int32_t oct = 0; oct < 2; oct++) {
        draw_black_key(oct, 1, 0u);
        draw_black_key(oct, 3, 0u);
        draw_black_key(oct, 6, 0u);
        draw_black_key(oct, 8, 0u);
        draw_black_key(oct, 10, 0u);
    }
    g_drawn_rel = -1;
    g_ui_inited = 1u;
}

static NOINLINE void refresh_ui(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited) draw_full_ui();
    if (g_active_rel >= 0 && now_ms >= g_active_until) {
        g_active_rel = -1;
    }
    if (g_drawn_rel != g_active_rel) {
        int8_t prev = g_drawn_rel;
        g_drawn_rel = g_active_rel;
        if (prev >= 0) draw_rel_key(prev, 0u);
        if (g_active_rel >= 0) draw_rel_key(g_active_rel, 1u);
    }
    if (g_hdr_dirty) draw_header();
}

/* ---- Note emission & keyboard mapping -------------------------------- */
static NOINLINE int32_t trigger_note(uint8_t midi, uint8_t vel, uint8_t preset, uint16_t dur_ms,
                                     char key_ch, const char* src, int64_t now_ms) {
    if (midi < AG_MIDI_MIN) midi = AG_MIDI_MIN;
    if (midi > AG_MIDI_MAX) midi = AG_MIDI_MAX;
    if (preset >= AG_KEYS_NUM_PRESETS) preset = AG_KEYS_PRESET_EPIANO;
    if (dur_ms == 0u) dur_ms = AG_KEYS_DEFAULT_DUR;

    ag_keys_msg_t msg;
    msg.seq = ++g_seq;
    msg.midi = midi;
    msg.vel = ag_clamp_vel(vel);
    msg.preset = preset;
    msg.dur_ms = dur_ms;
    msg.t_dev_ms = now_ms;

    uint32_t n = ag_encode_keys(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_KEYS, AG_TOPIC_KEYS_LEN, ev_buf, n) : K32_ERR_TOOBIG;

    g_last_midi = midi;
    g_have_note = 1u;
    int32_t rel = (int32_t)midi - (int32_t)g_base_midi;
    if (rel >= 0 && rel <= 24) {
        g_active_rel = (int8_t)rel;
        g_active_until = now_ms + FLASH_MS;
    }
    g_hdr_dirty = 1u;

    char nbuf[5];
    ag_midi_note_name(midi, nbuf);
    out_len = 0u;
    put("geektar-keys: note t_ms="); put_i64(now_ms);
    put(" seq="); put_u64(msg.seq);
    put(" key=");
    if (key_ch >= 33 && key_ch <= 126) put_ch(key_ch);
    else put("-");
    put(" midi="); put_u64(midi);
    put(" note="); put(nbuf);
    put(" vel="); put_u64(msg.vel);
    put(" preset="); put(ag_keys_preset_name(preset));
    put(" dur="); put_u64(dur_ms);
    put(" rc="); put_i64(rc);
    put(" src="); put(src);
    log_out();
    return rc;
}

/* Map Cardputer ASCII key to relative semitone 0..24, or -1 if control/unmapped */
static int8_t key_to_semi(char c) {
    if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    switch (c) {
        /* Bottom octave: C..C+12 */
        case 'z': return 0;  case 's': return 1;  case 'x': return 2;
        case 'd': return 3;  case 'c': return 4;  case 'v': return 5;
        case 'g': return 6;  case 'b': return 7;  case 'h': return 8;
        case 'n': return 9;  case 'j': return 10; case 'm': return 11;
        case ',': return 12;
        /* Upper octave: C+12..C+24 */
        case 'q': return 12; case '2': return 13; case 'w': return 14;
        case '3': return 15; case 'e': return 16; case 'r': return 17;
        case '5': return 18; case 't': return 19; case '6': return 20;
        case 'y': return 21; case '7': return 22; case 'u': return 23;
        case 'i': return 24;
        default:  return -1;
    }
}

static NOINLINE void handle_key(char c, int64_t now_ms) {
    int8_t semi = key_to_semi(c);
    if (semi >= 0) {
        uint32_t m = (uint32_t)g_base_midi + (uint32_t)semi;
        if (m > AG_MIDI_MAX) m = AG_MIDI_MAX;
        (void)trigger_note((uint8_t)m, g_vel, g_preset, AG_KEYS_DEFAULT_DUR, c, "kbd", now_ms);
        return;
    }

    if (c == '-' || c == '_' || c == '[') {
        if (g_base_midi >= 36u) g_base_midi = (uint8_t)(g_base_midi - 12u);
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-keys: octave t_ms="); put_i64(now_ms);
        put(" base_midi="); put_u64(g_base_midi);
        log_out();
    } else if (c == '=' || c == '+' || c == ']') {
        if (g_base_midi <= 60u) g_base_midi = (uint8_t)(g_base_midi + 12u);
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-keys: octave t_ms="); put_i64(now_ms);
        put(" base_midi="); put_u64(g_base_midi);
        log_out();
    } else if (c == '\t' || c == '0') {
        g_preset = (uint8_t)((g_preset + 1u) % AG_KEYS_NUM_PRESETS);
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-keys: preset t_ms="); put_i64(now_ms);
        put(" preset="); put(ag_keys_preset_name(g_preset));
        log_out();
    } else if (c == ' ' || c == '1') {
        g_loud = g_loud ? 0u : 1u;
        g_vel = g_loud ? 100u : 70u;
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-keys: vel t_ms="); put_i64(now_ms);
        put(" vel="); put_u64(g_vel);
        log_out();
    }
}

/* ---- HTTP helpers ---------------------------------------------------- */
static int path_eq(const char* p, uint32_t n, const char* lit) {
    uint32_t m = slen(lit);
    if (n != m) return 0;
    for (uint32_t i = 0u; i < n; i++) if (p[i] != lit[i]) return 0;
    return 1;
}

static int path_starts(const char* p, uint32_t n, const char* pre) {
    uint32_t m = slen(pre);
    if (n < m) return 0;
    for (uint32_t i = 0u; i < m; i++) if (p[i] != pre[i]) return 0;
    return 1;
}

static int query_u32(const char* q, const char* qend, const char* key, uint32_t* out) {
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
                if (v >= amp || *v < '0' || *v > '9') return 0;
                uint32_t acc = 0u;
                while (v < amp && *v >= '0' && *v <= '9') acc = acc * 10u + (uint32_t)(*v++ - '0');
                *out = acc;
                return 1;
            }
        }
        p = (amp < qend) ? amp + 1 : qend;
    }
    return 0;
}

static NOINLINE void build_status(int64_t now_ms, int32_t emit_rc, int include_rc) {
    char nbuf[5];
    ag_midi_note_name(g_last_midi, nbuf);
    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"geektar-keys\",\"seq\":"); put_u64(g_seq);
    put(",\"base_midi\":"); put_u64(g_base_midi);
    put(",\"preset\":"); put_u64(g_preset);
    put(",\"preset_name\":\""); put(ag_keys_preset_name(g_preset)); put("\"");
    put(",\"vel\":"); put_u64(g_vel);
    put(",\"last_midi\":"); put_u64(g_last_midi);
    put(",\"last_note\":\""); put(nbuf); put("\"");
    if (include_rc) { put(",\"emit_rc\":"); put_i64(emit_rc); }
    put(",\"disp_ok\":"); put(g_disp_ok ? "true" : "false");
    put(",\"t_ms\":"); put_i64(now_ms);
    put("}\n");
}

/* ---- Guest exports --------------------------------------------------- */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(req_buf) ? (uint32_t)(uintptr_t)req_buf : 0u;
}

K32_EXPORT("k32_init") int32_t k32_init(void) {
    int64_t now_ms = k32_time_ms();
    int32_t w = 0, h = 0, fmt = 0;
    g_disp_ok = (k32_display_info(&w, &h, &fmt) == 0 && w > 0 && h > 0) ? 1 : 0;

    out_len = 0u;
    put("geektar-keys: init t_ms="); put_i64(now_ms);
    put(" disp="); put_i64(w); put("x"); put_i64(h);
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" base_midi="); put_u64(g_base_midi);
    put(" preset="); put(ag_keys_preset_name(g_preset));
    log_out();

    if (g_disp_ok) draw_full_ui();
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();
    int32_t k;
    while ((k = k32_key_read()) >= 0) {
        handle_key((char)k, now_ms);
    }
    refresh_ui(now_ms);
    return 1; /* 10 ms responsive keyboard polling */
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

    /* Locate optional request body after blank line */
    const char* body = uri_end;
    while (body + 1 < end && !(body[0] == '\n' && body[1] == '\n')) body++;
    const char* bstart = (body + 2 <= end) ? body + 2 : end;
    uint32_t blen = (uint32_t)(end - bstart);

    const char* path = uri;
    if (path_starts(path, path_len, "/airguitar/keys")) { path += 15u; path_len -= 15u; }
    else if (path_starts(path, path_len, "/keys"))      { path += 5u;  path_len -= 5u; }
    if (path_len == 0u) { path = "/"; path_len = 1u; }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/note")) {
        uint32_t midi = g_last_midi, vel = g_vel, preset = g_preset, dur = AG_KEYS_DEFAULT_DUR;
        (void)query_u32(q, uri_end, "midi", &midi);
        (void)query_u32(q, uri_end, "vel", &vel);
        (void)query_u32(q, uri_end, "preset", &preset);
        (void)query_u32(q, uri_end, "dur", &dur);
        if (blen > 2u) {
            (void)ag_json_get_u32(bstart, blen, "midi", &midi);
            (void)ag_json_get_u32(bstart, blen, "vel", &vel);
            (void)ag_json_get_u32(bstart, blen, "preset", &preset);
            (void)ag_json_get_u32(bstart, blen, "dur", &dur);
        }
        if (preset < AG_KEYS_NUM_PRESETS) g_preset = (uint8_t)preset;
        int32_t rc = trigger_note((uint8_t)midi, (uint8_t)vel, (uint8_t)preset, (uint16_t)dur, 0, "http", now_ms);
        refresh_ui(now_ms);
        build_status(now_ms, rc, 1);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/") || path_eq(path, path_len, "/status")) {
        build_status(now_ms, 0, 0);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    out_len = 0u;
    put("{\"ok\":false,\"error\":\"GET /status, POST /note?midi=60&vel=90&preset=0\"}\n");
    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write(out_buf, out_len);
    k32_resp_end();
    return 404;
}
