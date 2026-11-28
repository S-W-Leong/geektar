/*
 * airguitar_proto.h - Shared kube32 event-bus protocol and guitar constants
 * for the 3-node kube32 air guitar prototype:
 *   - airguitar-strum (AtomS3 Lite): emits airguitar.control, airguitar.strum
 *   - airguitar-neck  (ESP-Mosaico): consumes control/strum, emits airguitar.state, airguitar.play
 *   - airguitar-synth (Mac node):    consumes control/state/strum/play, plays CoreAudio guitar audio
 *
 * Freestanding C99/C11 & C++ compatible (no libc required).
 * All event payloads are compact ASCII JSON strictly <= AG_MAX_PAYLOAD_BYTES (160 B),
 * safely under K32_MAX_EVENT_BYTES (200 B) for ESP-NOW and UDP cross-node bridging.
 */
#ifndef AIRGUITAR_PROTO_H
#define AIRGUITAR_PROTO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Protocol version & limits --------------------------------------- */
#define AG_PROTO_VERSION      1u
#define AG_MAX_PAYLOAD_BYTES  160u  /* < K32_MAX_EVENT_BYTES (200) */

/* ---- Channel event topics (kube32.io/event-topics) ------------------- */
#define AG_TOPIC_CONTROL      "airguitar.control"
#define AG_TOPIC_CONTROL_LEN  17u
#define AG_TOPIC_STRUM        "airguitar.strum"
#define AG_TOPIC_STRUM_LEN    15u
#define AG_TOPIC_STATE        "airguitar.state"
#define AG_TOPIC_STATE_LEN    15u
#define AG_TOPIC_PLAY         "airguitar.play"
#define AG_TOPIC_PLAY_LEN     14u

/* ---- Control actions on airguitar.control ---------------------------- */
#define AG_CTRL_CALIBRATE     1u  /* First click: lock reference position (fret=0, x_mm=0) */
#define AG_CTRL_RESET         2u  /* Reset back to uncalibrated / waiting-for-reference */
#define AG_CTRL_RECALIBRATE   3u  /* Long press (>=1500ms): re-capture reference position */

/* ---- Guitar geometry & standard 6-string tuning ---------------------- */
/* String index convention:
 *   0 = bit 0 (0x01) = String 6 = E2 (low E,  82.41 Hz, thick)
 *   1 = bit 1 (0x02) = String 5 = A2 (       110.00 Hz)
 *   2 = bit 2 (0x04) = String 4 = D3 (       146.83 Hz)
 *   3 = bit 3 (0x08) = String 3 = G3 (       196.00 Hz)
 *   4 = bit 4 (0x10) = String 2 = B3 (       246.94 Hz)
 *   5 = bit 5 (0x20) = String 1 = E4 (high e, 329.63 Hz, thin)
 */
#define AG_NUM_STRINGS        6u
#define AG_ALL_STRINGS_MASK   0x3Fu
#define AG_MAX_FRET           20u
#define AG_LONG_PRESS_MS      1500u

static const float AG_OPEN_FREQ_HZ[AG_NUM_STRINGS] = {
    82.41f,   /* 0: E2 */
    110.00f,  /* 1: A2 */
    146.83f,  /* 2: D3 */
    196.00f,  /* 3: G3 */
    246.94f,  /* 4: B3 */
    329.63f   /* 5: E4 */
};

/* Open string frequencies in centi-Hz (exact integer form for no-float pods) */
static const uint32_t AG_OPEN_FREQ_CHZ[AG_NUM_STRINGS] = {
    8241u, 11000u, 14683u, 19600u, 24694u, 32963u
};

/* Open string MIDI note numbers: E2=40, A2=45, D3=50, G3=55, B3=59, E4=64 */
static const uint8_t AG_OPEN_MIDI[AG_NUM_STRINGS] = {
    40u, 45u, 50u, 55u, 59u, 64u
};

/* Equal-temperament semitone ratios 2^(f/12) for frets 0..20 */
static const float AG_FRET_RATIO[AG_MAX_FRET + 1u] = {
    1.0000000f, /*  0 */
    1.0594631f, /*  1 */
    1.1224620f, /*  2 */
    1.1892071f, /*  3 */
    1.2599210f, /*  4 */
    1.3348399f, /*  5 */
    1.4142136f, /*  6 */
    1.4983071f, /*  7 */
    1.5874011f, /*  8 */
    1.6817928f, /*  9 */
    1.7817974f, /* 10 */
    1.8877486f, /* 11 */
    2.0000000f, /* 12 */
    2.1189262f, /* 13 */
    2.2449241f, /* 14 */
    2.3784142f, /* 15 */
    2.5198421f, /* 16 */
    2.6696797f, /* 17 */
    2.8284271f, /* 18 */
    2.9966142f, /* 19 */
    3.1748021f  /* 20 */
};

static inline float ag_string_freq_hz(uint32_t string_idx, uint32_t fret) {
    if (string_idx >= AG_NUM_STRINGS) return 0.0f;
    if (fret > AG_MAX_FRET) fret = AG_MAX_FRET;
    return AG_OPEN_FREQ_HZ[string_idx] * AG_FRET_RATIO[fret];
}

static inline const char* ag_string_name(uint32_t string_idx) {
    static const char* const names[AG_NUM_STRINGS] = {
        "E2", "A2", "D3", "G3", "B3", "E4"
    };
    return string_idx < AG_NUM_STRINGS ? names[string_idx] : "?";
}

static inline char ag_string_short(uint32_t string_idx) {
    static const char chars[AG_NUM_STRINGS] = { 'E', 'A', 'D', 'G', 'B', 'e' };
    return string_idx < AG_NUM_STRINGS ? chars[string_idx] : '?';
}

static inline const char* ag_ctrl_action_name(uint32_t action) {
    if (action == AG_CTRL_CALIBRATE) return "calibrate";
    if (action == AG_CTRL_RESET) return "reset";
    if (action == AG_CTRL_RECALIBRATE) return "recalibrate";
    return "unknown";
}

/* Format musical note name (e.g. "E2", "F#2", "A4") for string_idx + fret into out[5].
 * Returns bytes written (excluding NUL). */
static inline uint32_t ag_note_name(uint32_t string_idx, uint32_t fret, char out[5]) {
    static const char* const pc[12] = {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
    };
    if (string_idx >= AG_NUM_STRINGS) {
        out[0] = '?'; out[1] = '\0';
        return 1u;
    }
    if (fret > AG_MAX_FRET) fret = AG_MAX_FRET;
    uint32_t midi = (uint32_t)AG_OPEN_MIDI[string_idx] + fret;
    const char* n = pc[midi % 12u];
    int32_t oct = (int32_t)(midi / 12u) - 1;
    uint32_t pos = 0;
    out[pos++] = n[0];
    if (n[1]) out[pos++] = n[1];
    if (oct < 0) {
        out[pos++] = '-';
        oct = -oct;
    }
    out[pos++] = (char)('0' + (oct % 10));
    out[pos] = '\0';
    return pos;
}

/* Format a 6-bit string mask as comma-separated open names (e.g. "E2,A2,D3") or "none".
 * Returns bytes written (excluding NUL). */
static inline uint32_t ag_format_strings_mask(uint8_t mask, char* buf, uint32_t cap) {
    if (!buf || cap == 0u) return 0u;
    uint32_t pos = 0u;
    mask &= AG_ALL_STRINGS_MASK;
    if (mask == 0u) {
        const char* s = "none";
        while (*s && pos + 1u < cap) buf[pos++] = *s++;
        buf[pos] = '\0';
        return pos;
    }
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        if ((mask & (1u << i)) == 0u) continue;
        if (pos > 0u && pos + 1u < cap) buf[pos++] = ',';
        const char* name = ag_string_name(i);
        while (*name && pos + 1u < cap) buf[pos++] = *name++;
    }
    buf[pos] = '\0';
    return pos;
}

/* ---- Message structs ------------------------------------------------- */

/* Topic: airguitar.control */
typedef struct {
    uint32_t seq;        /* Monotonic AtomS3 Lite event seq */
    int64_t  t_atom_ms;  /* k32_time_ms() on AtomS3 Lite */
    uint32_t action;     /* AG_CTRL_CALIBRATE | AG_CTRL_RESET | AG_CTRL_RECALIBRATE */
    uint32_t press_ms;   /* Button hold duration in ms (0 if HTTP/sim triggered) */
} ag_control_msg_t;

/* Topic: airguitar.strum */
typedef struct {
    uint32_t seq;        /* Monotonic strum seq (echoed in airguitar.play) */
    int64_t  t_atom_ms;  /* k32_time_ms() on AtomS3 Lite */
    uint32_t press_ms;   /* Button hold duration in ms (0 if HTTP/sim triggered) */
} ag_strum_msg_t;

/* Topic: airguitar.state */
typedef struct {
    uint32_t seq;          /* Monotonic telemetry seq on Mosaico */
    uint8_t  calibrated;   /* 0 = waiting for reference, 1 = calibrated */
    uint8_t  fret;         /* Current fret 0..AG_MAX_FRET */
    uint8_t  strings_mask; /* Bits 0..5 = E2..E4 currently touched */
    int32_t  x_mm;         /* Rotation-adjusted local-X displacement in mm */
    int64_t  t_mosaico_ms; /* k32_time_ms() on ESP-Mosaico */
} ag_state_msg_t;

/* Topic: airguitar.play */
typedef struct {
    uint32_t seq;          /* Echoed seq from triggering airguitar.strum */
    uint8_t  calibrated;   /* 0 or 1 at strum latch time */
    uint8_t  fret;         /* Latched fret 0..AG_MAX_FRET */
    uint8_t  strings_mask; /* Latched 6-bit mask of pressed strings */
    int32_t  x_mm;         /* Latched displacement in mm */
    int64_t  t_atom_ms;    /* Echoed t_atom_ms from airguitar.strum */
    int64_t  t_mosaico_ms; /* k32_time_ms() on ESP-Mosaico at latch time */
} ag_play_msg_t;

/* ---- Internal freestanding text/JSON helpers ------------------------- */

static inline int ag_topic_eq(const char* topic, uint32_t topic_len, const char* expected) {
    uint32_t i = 0u;
    while (i < topic_len && expected[i] != '\0') {
        if (topic[i] != expected[i]) return 0;
        i++;
    }
    return (i == topic_len && expected[i] == '\0') ? 1 : 0;
}

typedef struct {
    char*    buf;
    uint32_t cap;
    uint32_t len;
    int      overflow;
} ag_writer_t;

static inline void ag_w_init(ag_writer_t* w, char* buf, uint32_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0u;
    w->overflow = 0;
}

static inline void ag_w_ch(ag_writer_t* w, char c) {
    if (w->len < w->cap) {
        w->buf[w->len++] = c;
    } else {
        w->overflow = 1;
    }
}

static inline void ag_w_str(ag_writer_t* w, const char* s) {
    while (*s) ag_w_ch(w, *s++);
}

static inline void ag_w_u64(ag_writer_t* w, uint64_t v) {
    char tmp[24];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    while (n > 0u) ag_w_ch(w, tmp[--n]);
}

static inline void ag_w_i64(ag_writer_t* w, int64_t v) {
    if (v < 0) {
        ag_w_ch(w, '-');
        /* Avoid UB on INT64_MIN */
        uint64_t mag = (uint64_t)(-(v + 1)) + 1u;
        ag_w_u64(w, mag);
    } else {
        ag_w_u64(w, (uint64_t)v);
    }
}

static inline uint32_t ag_w_finish(ag_writer_t* w) {
    if (w->overflow || w->len > AG_MAX_PAYLOAD_BYTES) return 0u;
    if (w->len < w->cap) w->buf[w->len] = '\0';
    return w->len;
}

/* Locate `"<key>":<int64>` inside a flat JSON object [data, data+len).
 * Returns 1 if parsed cleanly, 0 otherwise. */
static inline int ag_json_get_i64(const char* data, uint32_t len, const char* key, int64_t* out) {
    if (!data || !key || !out) return 0;
    uint32_t klen = 0u;
    while (key[klen] != '\0') klen++;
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

        int neg = 0;
        if (data[p] == '-') {
            neg = 1;
            p++;
        } else if (data[p] == '+') {
            p++;
        }
        if (p >= len || data[p] < '0' || data[p] > '9') return 0;

        uint64_t acc = 0u;
        while (p < len && data[p] >= '0' && data[p] <= '9') {
            acc = acc * 10u + (uint64_t)(data[p] - '0');
            p++;
        }
        *out = neg ? -(int64_t)acc : (int64_t)acc;
        return 1;
    }
    return 0;
}

static inline int ag_json_get_u32(const char* data, uint32_t len, const char* key, uint32_t* out) {
    int64_t v = 0;
    if (!ag_json_get_i64(data, len, key, &v) || v < 0) return 0;
    *out = (uint32_t)v;
    return 1;
}

/* ---- Encoders (return payload length in bytes, or 0 on error) -------- */

/* {"v":1,"act":1,"seq":1,"t_atom":1234,"dur":42} */
static inline uint32_t ag_encode_control(char* buf, uint32_t cap, const ag_control_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":");       ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"act\":");    ag_w_u64(&w, m->action);
    ag_w_str(&w, ",\"seq\":");    ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"t_atom\":"); ag_w_i64(&w, m->t_atom_ms);
    ag_w_str(&w, ",\"dur\":");    ag_w_u64(&w, m->press_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"seq":2,"t_atom":2345,"dur":38} */
static inline uint32_t ag_encode_strum(char* buf, uint32_t cap, const ag_strum_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":");       ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"seq\":");    ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"t_atom\":"); ag_w_i64(&w, m->t_atom_ms);
    ag_w_str(&w, ",\"dur\":");    ag_w_u64(&w, m->press_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"seq":10,"cal":1,"fret":5,"mask":7,"x":150,"t_mos":3000} */
static inline uint32_t ag_encode_state(char* buf, uint32_t cap, const ag_state_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":");      ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"seq\":");   ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"cal\":");   ag_w_u64(&w, m->calibrated ? 1u : 0u);
    ag_w_str(&w, ",\"fret\":");  ag_w_u64(&w, m->fret > AG_MAX_FRET ? AG_MAX_FRET : m->fret);
    ag_w_str(&w, ",\"mask\":");  ag_w_u64(&w, (uint32_t)(m->strings_mask & AG_ALL_STRINGS_MASK));
    ag_w_str(&w, ",\"x\":");     ag_w_i64(&w, m->x_mm);
    ag_w_str(&w, ",\"t_mos\":"); ag_w_i64(&w, m->t_mosaico_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"seq":2,"cal":1,"fret":5,"mask":7,"x":150,"t_atom":2345,"t_mos":2358} */
static inline uint32_t ag_encode_play(char* buf, uint32_t cap, const ag_play_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":");       ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"seq\":");    ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"cal\":");    ag_w_u64(&w, m->calibrated ? 1u : 0u);
    ag_w_str(&w, ",\"fret\":");   ag_w_u64(&w, m->fret > AG_MAX_FRET ? AG_MAX_FRET : m->fret);
    ag_w_str(&w, ",\"mask\":");   ag_w_u64(&w, (uint32_t)(m->strings_mask & AG_ALL_STRINGS_MASK));
    ag_w_str(&w, ",\"x\":");      ag_w_i64(&w, m->x_mm);
    ag_w_str(&w, ",\"t_atom\":"); ag_w_i64(&w, m->t_atom_ms);
    ag_w_str(&w, ",\"t_mos\":");  ag_w_i64(&w, m->t_mosaico_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* ---- Decoders (return 1 on valid payload, 0 on error) ---------------- */

static inline int ag_decode_control(const char* data, uint32_t len, ag_control_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, act = 0u, dur = 0u;
    int64_t t_atom = 0;
    if (!ag_json_get_u32(data, len, "act", &act)) return 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_i64(data, len, "t_atom", &t_atom)) return 0;
    (void)ag_json_get_u32(data, len, "dur", &dur);
    out->seq = seq;
    out->t_atom_ms = t_atom;
    out->action = act;
    out->press_ms = dur;
    return 1;
}

static inline int ag_decode_strum(const char* data, uint32_t len, ag_strum_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, dur = 0u;
    int64_t t_atom = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_i64(data, len, "t_atom", &t_atom)) return 0;
    (void)ag_json_get_u32(data, len, "dur", &dur);
    out->seq = seq;
    out->t_atom_ms = t_atom;
    out->press_ms = dur;
    return 1;
}

static inline int ag_decode_state(const char* data, uint32_t len, ag_state_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, cal = 0u, fret = 0u, mask = 0u;
    int64_t x = 0, t_mos = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_u32(data, len, "cal", &cal)) return 0;
    if (!ag_json_get_u32(data, len, "fret", &fret)) return 0;
    if (!ag_json_get_u32(data, len, "mask", &mask)) return 0;
    if (!ag_json_get_i64(data, len, "x", &x)) return 0;
    if (!ag_json_get_i64(data, len, "t_mos", &t_mos)) return 0;
    out->seq = seq;
    out->calibrated = (uint8_t)(cal ? 1u : 0u);
    out->fret = (uint8_t)(fret > AG_MAX_FRET ? AG_MAX_FRET : fret);
    out->strings_mask = (uint8_t)(mask & AG_ALL_STRINGS_MASK);
    out->x_mm = (int32_t)x;
    out->t_mosaico_ms = t_mos;
    return 1;
}

static inline int ag_decode_play(const char* data, uint32_t len, ag_play_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, cal = 0u, fret = 0u, mask = 0u;
    int64_t x = 0, t_atom = 0, t_mos = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_u32(data, len, "cal", &cal)) return 0;
    if (!ag_json_get_u32(data, len, "fret", &fret)) return 0;
    if (!ag_json_get_u32(data, len, "mask", &mask)) return 0;
    if (!ag_json_get_i64(data, len, "x", &x)) return 0;
    if (!ag_json_get_i64(data, len, "t_atom", &t_atom)) return 0;
    if (!ag_json_get_i64(data, len, "t_mos", &t_mos)) return 0;
    out->seq = seq;
    out->calibrated = (uint8_t)(cal ? 1u : 0u);
    out->fret = (uint8_t)(fret > AG_MAX_FRET ? AG_MAX_FRET : fret);
    out->strings_mask = (uint8_t)(mask & AG_ALL_STRINGS_MASK);
    out->x_mm = (int32_t)x;
    out->t_atom_ms = t_atom;
    out->t_mosaico_ms = t_mos;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* AIRGUITAR_PROTO_H */
