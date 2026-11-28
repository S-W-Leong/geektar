/*
 * geektar-drums: M5Stack Cardputer Adv 8-pad live drum machine Wasm pod.
 *
 * Built for Cardputer's 80 KiB internal RAM pool (no PSRAM):
 *   - 4 KiB linear memory cap, 512 B Wasm C stack, zero floats / zero libc.
 *   - Hardware: ST7789 240x135 display (DISPLAY), matrix keyboard (KEYBOARD),
 *     and cluster event bus (CHANNEL_IPC).
 *
 * Generous multi-key pad clusters:
 *   - Pad 0 KICK:   z, x, a, s, 1
 *   - Pad 1 SNARE:  c, v, d, f, 2
 *   - Pad 2 CHH:    g, h, b, n, 3
 *   - Pad 3 OHH:    j, k, m, 4
 *   - Pad 4 CLAP:   q, w, 5
 *   - Pad 5 TOM-HI: e, r, 6
 *   - Pad 6 TOM-LO: t, y, 7
 *   - Pad 7 CRASH:  u, i, o, p, 8
 *   - Space:        toggle 110 BPM backing groove (KICK-CHH-SNARE-CHH)
 *   - '-' / '=':    shift BPM (80..150, step 5)
 *
 * Emits: airguitar.drums via pods/common/airguitar_proto.h
 * HTTP (port 7000): GET /status, POST /hit?pad=0&vel=100, POST /groove?on=1&bpm=110
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

/* ---- Cardputer ST7789 240x135 layout & RGB565 palette ---------------- */
#define DISP_W          240
#define DISP_H          135
#define HDR_H           34
#define GRID_Y0         36
#define PAD_W           58
#define PAD_H           48
#define PAD_GAP         2
#define PAD_FLASH_MS    120

#define C_BG            0x0841u
#define C_HDR_BG        0x10A2u
#define C_DIV           0x39E7u
#define C_WHITE         0xFFFFu
#define C_GRAY          0x9CD3u
#define C_GREEN         0x07E8u
#define C_GOLD          0xFFE0u

/* Idle & flash colors per pad (0..7) */
static const uint16_t kPadIdleBg[AG_DRUM_NUM_PADS] = {
    0x6000u, /* 0 KICK   deep red */
    0x6180u, /* 1 SNARE  deep orange */
    0x02B0u, /* 2 CHH    deep cyan */
    0x0328u, /* 3 OHH    deep teal */
    0x5814u, /* 4 CLAP   deep magenta */
    0x5280u, /* 5 TOM-HI deep gold */
    0x0300u, /* 6 TOM-LO deep green */
    0x4A00u  /* 7 CRASH  deep amber */
};

static const uint16_t kPadHitBg[AG_DRUM_NUM_PADS] = {
    0xF9A6u, /* 0 KICK   bright red */
    0xFCA0u, /* 1 SNARE  bright orange */
    0x07FFu, /* 2 CHH    bright cyan */
    0x07ECu, /* 3 OHH    bright mint */
    0xF81Fu, /* 4 CLAP   bright magenta */
    0xFFE0u, /* 5 TOM-HI bright yellow */
    0x07E0u, /* 6 TOM-LO bright green */
    0xFD20u  /* 7 CRASH  bright gold */
};

static const char* const kPadShort[AG_DRUM_NUM_PADS] = {
    "KICK ", "SNARE", "CHH  ", "OHH  ", "CLAP ", "TOM-H", "TOM-L", "CRASH"
};

static const char* const kPadHint[AG_DRUM_NUM_PADS] = {
    "Z/A/1", "C/D/2", "G/B/3", "J/M/4", "Q/W/5", "E/R/6", "T/Y/7", "U/I/8"
};

/* 8-step eighth-note backing groove bitmasks (KICK-CHH-SNARE-CHH pattern) */
static const uint8_t kGrooveSteps[8] = {
    (1u << AG_DRUM_KICK)  | (1u << AG_DRUM_CHH),  /* 1   */
    (1u << AG_DRUM_CHH),                           /* 1 & */
    (1u << AG_DRUM_SNARE) | (1u << AG_DRUM_CHH),  /* 2   */
    (1u << AG_DRUM_CHH),                           /* 2 & */
    (1u << AG_DRUM_KICK)  | (1u << AG_DRUM_CHH),  /* 3   */
    (1u << AG_DRUM_KICK)  | (1u << AG_DRUM_CHH),  /* 3 & */
    (1u << AG_DRUM_SNARE) | (1u << AG_DRUM_CHH),  /* 4   */
    (1u << AG_DRUM_OHH)                            /* 4 & */
};

/* ---- Compact static buffers (well under 4 KiB total linear RAM) ------ */
static uint8_t req_buf[512];
static char out_buf[512];
static uint32_t out_len;
static char ev_buf[AG_MAX_PAYLOAD_BYTES + 8u];

static uint32_t g_seq = 0u;
static uint8_t  g_last_pad = AG_DRUM_KICK;
static uint8_t  g_have_hit = 0u;
static uint8_t  g_groove = 0u;
static uint8_t  g_groove_step = 0u;
static uint16_t g_bpm = 110u;
static int64_t  g_next_step_ms = 0;
static int32_t  g_disp_ok = 0;

/* Per-pad flash expiration & dirty diffing */
static int64_t  g_pad_until[AG_DRUM_NUM_PADS];
static uint8_t  g_drawn_flash_mask = 0u;
static uint8_t  g_ui_inited = 0u;
static uint8_t  g_hdr_dirty = 1u;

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

/* ---- ST7789 240x135 2x4 drum pad UI (dirty-region redraws) ----------- */
/* Top row = pads 4..7 (CLAP, TOM-H, TOM-L, CRASH); Bottom row = pads 0..3 (KICK, SNARE, CHH, OHH) */
static NOINLINE void draw_pad(uint8_t pad, uint8_t hot) {
    if (!g_disp_ok || pad >= AG_DRUM_NUM_PADS) return;
    int32_t row = (pad >= 4u) ? 0 : 1;
    int32_t col = (int32_t)(pad & 3u);
    int32_t x = 1 + col * (PAD_W + PAD_GAP);
    int32_t y = GRID_Y0 + row * (PAD_H + PAD_GAP);
    uint16_t bg = hot ? kPadHitBg[pad] : kPadIdleBg[pad];
    uint16_t fg = hot ? 0x0000u : C_WHITE;
    uint16_t sub = hot ? 0x0000u : C_GRAY;

    (void)k32_display_rect(x, y, PAD_W, PAD_H, bg);
    if (hot) {
        (void)k32_display_rect(x + 2, y + 2, PAD_W - 4, 3, C_WHITE);
    }
    (void)k32_display_text(x + 14, y + 14, kPadShort[pad], 5u, fg, bg);
    (void)k32_display_text(x + 14, y + 30, kPadHint[pad], 5u, sub, bg);
}

static NOINLINE void draw_header(void) {
    if (!g_disp_ok) return;
    (void)k32_display_rect(0, 0, DISP_W, HDR_H, C_HDR_BG);
    (void)k32_display_rect(0, HDR_H, DISP_W, 1, C_DIV);

    /* Line 1: Title + groove status + BPM */
    (void)k32_display_text(6, 4, "GEEKTAR DRUMS", 13u, C_WHITE, C_HDR_BG);
    uint16_t gbg = g_groove ? C_GREEN : 0x3186u;
    uint16_t gfg = g_groove ? 0x0000u : C_GRAY;
    (void)k32_display_rect(108, 2, 54, 12, gbg);
    (void)k32_display_text(114, 4, g_groove ? "GROOVE " : "MANUAL ", 7u, gfg, gbg);

    out_len = 0u;
    put_u64(g_bpm); put("BPM");
    while (out_len < 7u) put_ch(' ');
    (void)k32_display_text(172, 4, out_buf, 7u, C_GOLD, C_HDR_BG);

    /* Line 2: Last pad + hit count + legend */
    out_len = 0u;
    put("HIT:");
    put(g_have_hit ? ag_drum_name(g_last_pad) : "---");
    put("  #"); put_u64(g_seq);
    put("  SPC:BEAT -/+:BPM");
    while (out_len < 38u) put_ch(' ');
    (void)k32_display_text(6, 19, out_buf, 38u, C_GRAY, C_HDR_BG);
    g_hdr_dirty = 0u;
}

static NOINLINE void draw_full_ui(void) {
    if (!g_disp_ok) return;
    (void)k32_display_rect(0, GRID_Y0 - 1, DISP_W, DISP_H - GRID_Y0 + 1, C_BG);
    draw_header();
    for (uint8_t p = 0u; p < AG_DRUM_NUM_PADS; p++) draw_pad(p, 0u);
    g_drawn_flash_mask = 0u;
    g_ui_inited = 1u;
}

static NOINLINE void refresh_ui(int64_t now_ms) {
    if (!g_disp_ok) return;
    if (!g_ui_inited) draw_full_ui();

    uint8_t want_mask = 0u;
    for (uint8_t p = 0u; p < AG_DRUM_NUM_PADS; p++) {
        if (now_ms < g_pad_until[p]) want_mask |= (uint8_t)(1u << p);
    }
    uint8_t diff = want_mask ^ g_drawn_flash_mask;
    if (diff) {
        for (uint8_t p = 0u; p < AG_DRUM_NUM_PADS; p++) {
            if (diff & (1u << p)) {
                draw_pad(p, (want_mask & (1u << p)) ? 1u : 0u);
            }
        }
        g_drawn_flash_mask = want_mask;
    }
    if (g_hdr_dirty) draw_header();
}

/* ---- Pad trigger & keyboard mapping ---------------------------------- */
static NOINLINE int32_t trigger_pad(uint8_t pad, uint8_t vel, const char* src, int64_t now_ms) {
    if (pad >= AG_DRUM_NUM_PADS) pad = AG_DRUM_KICK;

    ag_drums_msg_t msg;
    msg.seq = ++g_seq;
    msg.pad = pad;
    msg.vel = ag_clamp_vel(vel);
    msg.t_dev_ms = now_ms;

    uint32_t n = ag_encode_drums(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_DRUMS, AG_TOPIC_DRUMS_LEN, ev_buf, n) : K32_ERR_TOOBIG;

    g_last_pad = pad;
    g_have_hit = 1u;
    g_pad_until[pad] = now_ms + PAD_FLASH_MS;
    g_hdr_dirty = 1u;

    out_len = 0u;
    put("geektar-drums: hit t_ms="); put_i64(now_ms);
    put(" seq="); put_u64(msg.seq);
    put(" pad="); put_u64(pad);
    put(" name="); put(ag_drum_name(pad));
    put(" vel="); put_u64(msg.vel);
    put(" rc="); put_i64(rc);
    put(" src="); put(src);
    log_out();
    return rc;
}

static int8_t key_to_pad(char c) {
    if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    switch (c) {
        case 'z': case 'x': case 'a': case 's': case '1': return AG_DRUM_KICK;
        case 'c': case 'v': case 'd': case 'f': case '2': return AG_DRUM_SNARE;
        case 'g': case 'h': case 'b': case 'n': case '3': return AG_DRUM_CHH;
        case 'j': case 'k': case 'm': case '4':           return AG_DRUM_OHH;
        case 'q': case 'w': case '5':                     return AG_DRUM_CLAP;
        case 'e': case 'r': case '6':                     return AG_DRUM_TOM_HI;
        case 't': case 'y': case '7':                     return AG_DRUM_TOM_LO;
        case 'u': case 'i': case 'o': case 'p': case '8': return AG_DRUM_CRASH;
        default: return -1;
    }
}

static NOINLINE void handle_key(char c, int64_t now_ms) {
    int8_t pad = key_to_pad(c);
    if (pad >= 0) {
        (void)trigger_pad((uint8_t)pad, 100u, "kbd", now_ms);
        return;
    }
    if (c == ' ') {
        g_groove = g_groove ? 0u : 1u;
        g_groove_step = 0u;
        g_next_step_ms = now_ms;
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-drums: groove t_ms="); put_i64(now_ms);
        put(" on="); put_u64(g_groove);
        put(" bpm="); put_u64(g_bpm);
        log_out();
    } else if (c == '-' || c == '_' || c == '[') {
        if (g_bpm > 80u) g_bpm = (uint16_t)(g_bpm - 5u);
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-drums: bpm t_ms="); put_i64(now_ms);
        put(" bpm="); put_u64(g_bpm);
        log_out();
    } else if (c == '=' || c == '+' || c == ']') {
        if (g_bpm < 150u) g_bpm = (uint16_t)(g_bpm + 5u);
        g_hdr_dirty = 1u;
        out_len = 0u;
        put("geektar-drums: bpm t_ms="); put_i64(now_ms);
        put(" bpm="); put_u64(g_bpm);
        log_out();
    }
}

static NOINLINE void step_groove(int64_t now_ms) {
    if (!g_groove || now_ms < g_next_step_ms) return;
    uint8_t mask = kGrooveSteps[g_groove_step & 7u];
    for (uint8_t p = 0u; p < AG_DRUM_NUM_PADS; p++) {
        if (mask & (1u << p)) {
            uint8_t v = (p == AG_DRUM_KICK || p == AG_DRUM_SNARE) ? 95u : 72u;
            (void)trigger_pad(p, v, "groove", now_ms);
        }
    }
    g_groove_step = (uint8_t)((g_groove_step + 1u) & 7u);
    int64_t eighth_ms = (int64_t)(30000u / g_bpm);
    g_next_step_ms = now_ms + eighth_ms;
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
    out_len = 0u;
    put("{\"ok\":true,\"pod\":\"geektar-drums\",\"seq\":"); put_u64(g_seq);
    put(",\"last_pad\":"); put_u64(g_last_pad);
    put(",\"last_name\":\""); put(ag_drum_name(g_last_pad)); put("\"");
    put(",\"groove\":"); put(g_groove ? "true" : "false");
    put(",\"bpm\":"); put_u64(g_bpm);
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
    put("geektar-drums: init t_ms="); put_i64(now_ms);
    put(" disp="); put_i64(w); put("x"); put_i64(h);
    put(" disp_ok="); put_u64((uint32_t)g_disp_ok);
    put(" bpm="); put_u64(g_bpm);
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
    step_groove(now_ms);
    refresh_ui(now_ms);
    return 1; /* 10 ms responsive drum & groove timing */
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

    const char* body = uri_end;
    while (body + 1 < end && !(body[0] == '\n' && body[1] == '\n')) body++;
    const char* bstart = (body + 2 <= end) ? body + 2 : end;
    uint32_t blen = (uint32_t)(end - bstart);

    const char* path = uri;
    if (path_starts(path, path_len, "/airguitar/drums")) { path += 16u; path_len -= 16u; }
    else if (path_starts(path, path_len, "/drums"))      { path += 6u;  path_len -= 6u; }
    if (path_len == 0u) { path = "/"; path_len = 1u; }

    int64_t now_ms = k32_time_ms();

    if (path_eq(path, path_len, "/hit")) {
        uint32_t pad = AG_DRUM_KICK, vel = 100u;
        (void)query_u32(q, uri_end, "pad", &pad);
        (void)query_u32(q, uri_end, "vel", &vel);
        if (blen > 2u) {
            (void)ag_json_get_u32(bstart, blen, "pad", &pad);
            (void)ag_json_get_u32(bstart, blen, "vel", &vel);
        }
        int32_t rc = trigger_pad((uint8_t)pad, (uint8_t)vel, "http", now_ms);
        refresh_ui(now_ms);
        build_status(now_ms, rc, 1);
        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out_buf, out_len);
        k32_resp_end();
        return 200;
    }

    if (path_eq(path, path_len, "/groove")) {
        uint32_t on = g_groove, bpm = g_bpm;
        if (query_u32(q, uri_end, "on", &on) || (blen > 2u && ag_json_get_u32(bstart, blen, "on", &on))) {
            g_groove = on ? 1u : 0u;
            g_groove_step = 0u;
            g_next_step_ms = now_ms;
        }
        if (query_u32(q, uri_end, "bpm", &bpm) || (blen > 2u && ag_json_get_u32(bstart, blen, "bpm", &bpm))) {
            if (bpm < 80u) bpm = 80u;
            if (bpm > 150u) bpm = 150u;
            g_bpm = (uint16_t)bpm;
        }
        g_hdr_dirty = 1u;
        refresh_ui(now_ms);
        build_status(now_ms, 0, 0);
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
    put("{\"ok\":false,\"error\":\"GET /status, POST /hit?pad=0&vel=100, POST /groove?on=1&bpm=110\"}\n");
    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write(out_buf, out_len);
    k32_resp_end();
    return 404;
}
