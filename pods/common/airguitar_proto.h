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
#define AG_TOPIC_SHAKER       "airguitar.shaker"
#define AG_TOPIC_SHAKER_LEN   16u
#define AG_TOPIC_KEYS         "airguitar.keys"
#define AG_TOPIC_KEYS_LEN     14u
#define AG_TOPIC_DRUMS        "airguitar.drums"
#define AG_TOPIC_DRUMS_LEN    15u
#define AG_TOPIC_NECKEXT      "airguitar.neckext"
#define AG_TOPIC_NECKEXT_LEN  17u

/* ---- Jam-band instrument constants ----------------------------------- */
#define AG_MIDI_MIN           24u
#define AG_MIDI_MAX           96u
#define AG_KEYS_PRESET_EPIANO 0u
#define AG_KEYS_PRESET_SYNTH  1u
#define AG_KEYS_PRESET_ORGAN  2u
#define AG_KEYS_NUM_PRESETS   3u
#define AG_KEYS_DEFAULT_DUR   550u

#define AG_DRUM_KICK          0u
#define AG_DRUM_SNARE         1u
#define AG_DRUM_CHH           2u
#define AG_DRUM_OHH           3u
#define AG_DRUM_CLAP          4u
#define AG_DRUM_TOM_HI        5u
#define AG_DRUM_TOM_LO        6u
#define AG_DRUM_CRASH         7u
#define AG_DRUM_NUM_PADS      8u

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
    int64_t  t_atom_ms;  /* k32_time_ms() on strummer device */
    uint32_t press_ms;   /* Button hold duration in ms (0 if HTTP/sim/touch triggered) */
    uint8_t  pluck_mask; /* Optional 6-bit string mask (0..63); 0 = full strum (legacy/Atom/cam) */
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
    uint8_t  has_frets;    /* 1 if per-string frets[6] is present, 0 otherwise */
    int8_t   frets[AG_NUM_STRINGS]; /* Optional per-string frets (-1 muted, 0 open, 1..20) */
} ag_play_msg_t;

/* Topic: airguitar.neckext (Mosaico #3 extended fretboard Frets 5..8 -> Mosaico #1) */
typedef struct {
    uint32_t seq;                   /* Monotonic neck-ext event seq */
    int8_t   frets[AG_NUM_STRINGS]; /* 0 = untouched on ext, 1..AG_MAX_FRET = pressed fret */
    int64_t  t_ext_ms;              /* k32_time_ms() on extended neck device */
} ag_neckext_msg_t;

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

/* Locate `"<key>":[f0,f1,f2,f3,f4,f5]` (6 signed ints clamped to -1..AG_MAX_FRET).
 * Returns 1 if parsed cleanly, 0 otherwise. */
static inline int ag_json_get_i8_array6(const char* data, uint32_t len, const char* key, int8_t out[AG_NUM_STRINGS]) {
    if (!data || !key || !out) return 0;
    uint32_t klen = 0u;
    while (key[klen] != '\0') klen++;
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
        if (p >= len || data[p] != '[') continue;
        p++;

        int8_t tmp[AG_NUM_STRINGS];
        for (uint32_t idx = 0u; idx < AG_NUM_STRINGS; idx++) {
            while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
            if (p >= len) return 0;
            int neg = 0;
            if (data[p] == '-') { neg = 1; p++; }
            else if (data[p] == '+') { p++; }
            if (p >= len || data[p] < '0' || data[p] > '9') return 0;
            int32_t v = 0;
            while (p < len && data[p] >= '0' && data[p] <= '9') {
                v = v * 10 + (int32_t)(data[p] - '0');
                p++;
            }
            if (neg) v = -v;
            if (v < -1) v = -1;
            if (v > (int32_t)AG_MAX_FRET) v = (int32_t)AG_MAX_FRET;
            tmp[idx] = (int8_t)v;
            while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
            if (idx + 1u < AG_NUM_STRINGS) {
                if (p >= len || data[p] != ',') return 0;
                p++;
            }
        }
        if (p >= len || data[p] != ']') return 0;
        for (uint32_t idx = 0u; idx < AG_NUM_STRINGS; idx++) out[idx] = tmp[idx];
        return 1;
    }
    return 0;
}

static inline void ag_w_frets6(ag_writer_t* w, const int8_t frets[AG_NUM_STRINGS]) {
    ag_w_ch(w, '[');
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        if (i > 0u) ag_w_ch(w, ',');
        int32_t f = (int32_t)frets[i];
        if (f < -1) f = -1;
        if (f > (int32_t)AG_MAX_FRET) f = (int32_t)AG_MAX_FRET;
        ag_w_i64(w, f);
    }
    ag_w_ch(w, ']');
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

/* {"v":1,"seq":2,"t_atom":2345,"dur":38} or with optional ,"pm":<1..63> */
static inline uint32_t ag_encode_strum(char* buf, uint32_t cap, const ag_strum_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":");       ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"seq\":");    ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"t_atom\":"); ag_w_i64(&w, m->t_atom_ms);
    ag_w_str(&w, ",\"dur\":");    ag_w_u64(&w, m->press_ms);
    uint32_t pm = (uint32_t)(m->pluck_mask & AG_ALL_STRINGS_MASK);
    if (pm != 0u) {
        ag_w_str(&w, ",\"pm\":"); ag_w_u64(&w, pm);
    }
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

/* {"v":1,"seq":2,"cal":1,"fret":5,"mask":7,"x":150,"t_atom":2345,"t_mos":2358}
 * Optional per-string frets: ,"f":[3,2,0,0,0,3] when m->has_frets != 0 */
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
    if (m->has_frets) {
        ag_w_str(&w, ",\"f\":");
        ag_w_frets6(&w, m->frets);
    }
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"inst":"neckext","seq":1,"f":[0,0,5,7,5,0],"t":12345} */
static inline uint32_t ag_encode_neckext(char* buf, uint32_t cap, const ag_neckext_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":"); ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"inst\":\"neckext\",\"seq\":"); ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"f\":"); ag_w_frets6(&w, m->frets);
    ag_w_str(&w, ",\"t\":"); ag_w_i64(&w, m->t_ext_ms);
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
    uint32_t seq = 0u, dur = 0u, pm = 0u;
    int64_t t_atom = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_i64(data, len, "t_atom", &t_atom)) return 0;
    (void)ag_json_get_u32(data, len, "dur", &dur);
    (void)ag_json_get_u32(data, len, "pm", &pm);
    out->seq = seq;
    out->t_atom_ms = t_atom;
    out->press_ms = dur;
    out->pluck_mask = (uint8_t)(pm & AG_ALL_STRINGS_MASK);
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
    if (ag_json_get_i8_array6(data, len, "f", out->frets)) {
        out->has_frets = 1u;
    } else {
        out->has_frets = 0u;
        for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) out->frets[i] = 0;
    }
    return 1;
}

static inline int ag_decode_neckext(const char* data, uint32_t len, ag_neckext_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u;
    int64_t t_ext = 0;
    int8_t frets[AG_NUM_STRINGS];
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_i8_array6(data, len, "f", frets)) return 0;
    if (!ag_json_get_i64(data, len, "t", &t_ext)) t_ext = 0;
    out->seq = seq;
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) {
        out->frets[i] = frets[i] < 0 ? 0 : frets[i];
    }
    out->t_ext_ms = t_ext;
    return 1;
}

/* ---- Jam-band instrument helpers & codecs ---------------------------- */

/* Equal-temperament MIDI note frequency: 440 * 2^((midi - 69) / 12) without libm */
static inline float ag_midi_freq_hz(uint32_t midi) {
    if (midi > 127u) midi = 127u;
    int32_t diff = (int32_t)midi - 69;
    int32_t oct = 0;
    while (diff >= 12) { diff -= 12; oct++; }
    while (diff < 0)   { diff += 12; oct--; }
    float f = 440.0f * AG_FRET_RATIO[(uint32_t)diff];
    while (oct > 0) { f *= 2.0f; oct--; }
    while (oct < 0) { f *= 0.5f; oct++; }
    return f;
}

/* Format MIDI note number (e.g. 60 -> "C4", 69 -> "A4") into out[5]. */
static inline uint32_t ag_midi_note_name(uint32_t midi, char out[5]) {
    static const char* const pc[12] = {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
    };
    if (midi > 127u) midi = 127u;
    const char* n = pc[midi % 12u];
    int32_t oct = (int32_t)(midi / 12u) - 1;
    uint32_t pos = 0u;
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

static inline const char* ag_keys_preset_name(uint32_t preset) {
    static const char* const names[AG_KEYS_NUM_PRESETS] = {
        "epiano", "synth", "organ"
    };
    return preset < AG_KEYS_NUM_PRESETS ? names[preset] : "epiano";
}

static inline const char* ag_drum_name(uint32_t pad) {
    static const char* const names[AG_DRUM_NUM_PADS] = {
        "kick", "snare", "chh", "ohh", "clap", "tom_hi", "tom_lo", "crash"
    };
    return pad < AG_DRUM_NUM_PADS ? names[pad] : "kick";
}

/* Topic: airguitar.shaker */
typedef struct {
    uint32_t seq;      /* Monotonic shaker event seq */
    uint8_t  vel;      /* 1..100 */
    uint8_t  accent;   /* 0 = soft back-shake, 1 = accented forward-shake */
    int64_t  t_dev_ms; /* k32_time_ms() on shaker device */
} ag_shaker_msg_t;

/* Topic: airguitar.keys */
typedef struct {
    uint32_t seq;      /* Monotonic keys event seq */
    uint8_t  midi;     /* MIDI note 24..96 */
    uint8_t  vel;      /* 1..100 */
    uint8_t  preset;   /* 0=epiano, 1=synth, 2=organ */
    uint16_t dur_ms;   /* Note duration ms (e.g. 450..750) */
    int64_t  t_dev_ms; /* k32_time_ms() on keys device */
} ag_keys_msg_t;

/* Topic: airguitar.drums */
typedef struct {
    uint32_t seq;      /* Monotonic drums event seq */
    uint8_t  pad;      /* 0..7 (AG_DRUM_*) */
    uint8_t  vel;      /* 1..100 */
    int64_t  t_dev_ms; /* k32_time_ms() on drums device */
} ag_drums_msg_t;

static inline uint8_t ag_clamp_vel(uint32_t v) {
    if (v < 1u) return 1u;
    if (v > 100u) return 100u;
    return (uint8_t)v;
}

/* {"v":1,"inst":"shaker","seq":1,"vel":95,"accent":1,"t_dev":12345} */
static inline uint32_t ag_encode_shaker(char* buf, uint32_t cap, const ag_shaker_msg_t* m) {
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":"); ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"inst\":\"shaker\",\"seq\":"); ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"vel\":");    ag_w_u64(&w, ag_clamp_vel(m->vel));
    ag_w_str(&w, ",\"accent\":"); ag_w_u64(&w, m->accent ? 1u : 0u);
    ag_w_str(&w, ",\"t_dev\":");  ag_w_i64(&w, m->t_dev_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"inst":"keys","seq":1,"midi":60,"vel":90,"preset":0,"dur":550,"t_dev":12345} */
static inline uint32_t ag_encode_keys(char* buf, uint32_t cap, const ag_keys_msg_t* m) {
    uint32_t midi = m->midi;
    if (midi < AG_MIDI_MIN) midi = AG_MIDI_MIN;
    if (midi > AG_MIDI_MAX) midi = AG_MIDI_MAX;
    uint32_t preset = m->preset < AG_KEYS_NUM_PRESETS ? m->preset : 0u;
    uint32_t dur = m->dur_ms ? m->dur_ms : AG_KEYS_DEFAULT_DUR;
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":"); ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"inst\":\"keys\",\"seq\":"); ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"midi\":");   ag_w_u64(&w, midi);
    ag_w_str(&w, ",\"vel\":");    ag_w_u64(&w, ag_clamp_vel(m->vel));
    ag_w_str(&w, ",\"preset\":"); ag_w_u64(&w, preset);
    ag_w_str(&w, ",\"dur\":");    ag_w_u64(&w, dur);
    ag_w_str(&w, ",\"t_dev\":");  ag_w_i64(&w, m->t_dev_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

/* {"v":1,"inst":"drums","seq":1,"pad":0,"vel":100,"t_dev":12345} */
static inline uint32_t ag_encode_drums(char* buf, uint32_t cap, const ag_drums_msg_t* m) {
    uint32_t pad = m->pad < AG_DRUM_NUM_PADS ? m->pad : 0u;
    ag_writer_t w;
    ag_w_init(&w, buf, cap);
    ag_w_str(&w, "{\"v\":"); ag_w_u64(&w, AG_PROTO_VERSION);
    ag_w_str(&w, ",\"inst\":\"drums\",\"seq\":"); ag_w_u64(&w, m->seq);
    ag_w_str(&w, ",\"pad\":");   ag_w_u64(&w, pad);
    ag_w_str(&w, ",\"vel\":");   ag_w_u64(&w, ag_clamp_vel(m->vel));
    ag_w_str(&w, ",\"t_dev\":"); ag_w_i64(&w, m->t_dev_ms);
    ag_w_ch(&w, '}');
    return ag_w_finish(&w);
}

static inline int ag_decode_shaker(const char* data, uint32_t len, ag_shaker_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, vel = 80u, accent = 1u;
    int64_t t_dev = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_u32(data, len, "vel", &vel)) return 0;
    (void)ag_json_get_u32(data, len, "accent", &accent);
    if (!ag_json_get_i64(data, len, "t_dev", &t_dev)) t_dev = 0;
    out->seq = seq;
    out->vel = ag_clamp_vel(vel);
    out->accent = (uint8_t)(accent ? 1u : 0u);
    out->t_dev_ms = t_dev;
    return 1;
}

static inline int ag_decode_keys(const char* data, uint32_t len, ag_keys_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, midi = 60u, vel = 85u, preset = 0u, dur = AG_KEYS_DEFAULT_DUR;
    int64_t t_dev = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_u32(data, len, "midi", &midi)) return 0;
    (void)ag_json_get_u32(data, len, "vel", &vel);
    (void)ag_json_get_u32(data, len, "preset", &preset);
    (void)ag_json_get_u32(data, len, "dur", &dur);
    if (!ag_json_get_i64(data, len, "t_dev", &t_dev)) t_dev = 0;
    if (midi < AG_MIDI_MIN) midi = AG_MIDI_MIN;
    if (midi > AG_MIDI_MAX) midi = AG_MIDI_MAX;
    out->seq = seq;
    out->midi = (uint8_t)midi;
    out->vel = ag_clamp_vel(vel);
    out->preset = (uint8_t)(preset < AG_KEYS_NUM_PRESETS ? preset : 0u);
    out->dur_ms = (uint16_t)(dur > 0u && dur <= 3000u ? dur : AG_KEYS_DEFAULT_DUR);
    out->t_dev_ms = t_dev;
    return 1;
}

static inline int ag_decode_drums(const char* data, uint32_t len, ag_drums_msg_t* out) {
    if (!data || !out) return 0;
    uint32_t seq = 0u, pad = 0u, vel = 90u;
    int64_t t_dev = 0;
    if (!ag_json_get_u32(data, len, "seq", &seq)) return 0;
    if (!ag_json_get_u32(data, len, "pad", &pad)) return 0;
    (void)ag_json_get_u32(data, len, "vel", &vel);
    if (!ag_json_get_i64(data, len, "t_dev", &t_dev)) t_dev = 0;
    out->seq = seq;
    out->pad = (uint8_t)(pad < AG_DRUM_NUM_PADS ? pad : 0u);
    out->vel = ag_clamp_vel(vel);
    out->t_dev_ms = t_dev;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* AIRGUITAR_PROTO_H */
