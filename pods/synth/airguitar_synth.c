/*
 * airguitar-synth: Unified 4-Instrument Live Jam Band Synthesizer Wasm pod
 * running on Mac CoreAudio (48 kHz 12-voice polyphonic AudioQueue mixer).
 *
 * Subscribes via kube32.io/event-topics to all 7 jam-band topics:
 *   - airguitar.control  (calibrate / recalibrate / reset -> confirmation chime)
 *   - airguitar.state    (live fret / strings_mask / x_mm telemetry from ESP-Mosaico)
 *   - airguitar.strum    (trigger from AtomS3 Lite / cam-strum -> fallback if play lags)
 *   - airguitar.play     (latched strum + fret + strings_mask -> 6-string Karplus-Strong guitar)
 *   - airguitar.shaker   (Atom shaker -> studio egg-shaker / cabasa burst)
 *   - airguitar.keys     (Cardputer keys -> epiano / synth / organ MIDI voices)
 *   - airguitar.drums    (Cardputer Adv drums -> 8-pad analog drum kit)
 *
 * HTTP endpoints (on pod port, e.g. 17000/17001 on macOS):
 *   GET  /status   (or /)                       JSON diagnostics, per-instrument counts & live state
 *   GET  /history?limit=20&since_seq=0&source=player|coach|all&instrument=all|guitar|shaker|keys|drums
 *                                               Ring buffer of last 32 played events + live neck state
 *   POST /play     (alias POST /inject)         Coach / test sound injection (query or JSON body):
 *                                                 - Guitar: chord, note, frets, fret+strings_mask, sequence
 *                                                 - Shaker: instrument=shaker, vel, accent
 *                                                 - Keys:   instrument=keys, midi, preset (0..2 or name), vel, dur
 *                                                 - Drums:  instrument=drums, pad (0..7 or name), vel
 *   POST /test-strum?fret=0&strings=63          Direct test strum
 *   POST /test-chime                            Direct calibration chime
 */
#include "runtime/k32_app_abi.h"
#include "airguitar_proto.h"

/* ---- Synthesis parameters -------------------------------------------- */
#define SYNTH_RATE             22050u
#define SYNTH_SAMPLES          22050u   /* 1.000 s max per k32_audio_play call */
#define CHIME_SAMPLES          7718u    /* 0.350 s two-tone calibration chime */
#define RESET_CHIME_SAMPLES    6174u    /* 0.280 s reset blip */
#define DEFAULT_STAGGER_MS     9u       /* crisp down-strum stagger between active strings */
#define MAX_STAGGER_MS         220u     /* arpeggio stagger upper bound */
#define KS_MAX_DELAY           384u     /* >= 22050 / 82.41 (~268 samples) */

#define FALLBACK_DELAY_MS      150      /* offline-neck failsafe wait for airguitar.play before fallback */
#define DEDUP_RING_SIZE        16u
#define HIST_CAP               32u
#define COACH_QUEUE_CAP        8u

#define SRC_PLAYER             0u
#define SRC_COACH              1u

#define INST_GUITAR            0u
#define INST_SHAKER            1u
#define INST_KEYS              2u
#define INST_DRUMS             3u

/* ---- Data types ------------------------------------------------------ */

typedef struct {
    uint32_t seq;                    /* Strictly monotonic history seq (1, 2, ...) */
    uint32_t strum_seq;              /* Source device event seq (0 for coach) */
    uint8_t  source;                 /* SRC_PLAYER or SRC_COACH */
    uint8_t  instrument;             /* INST_GUITAR | SHAKER | KEYS | DRUMS */
    uint8_t  calibrated;
    uint8_t  fret;                   /* Guitar base fret */
    uint8_t  pressed_mask;           /* Guitar raw touched mask */
    uint8_t  strings_mask;           /* Guitar effective played mask */
    int8_t   frets[AG_NUM_STRINGS];  /* Guitar per-string fret 0..20, or -1 if muted */
    uint8_t  vel;                    /* Velocity 1..100 */
    uint8_t  meta_a;                 /* Shaker: accent | Keys: midi | Drums: pad */
    uint8_t  meta_b;                 /* Keys: preset (0..2) */
    uint16_t stagger_ms;             /* Guitar stagger_ms | Keys dur_ms */
    int32_t  x_mm;
    int32_t  latency_ms;
    int32_t  synth_ms;
    int32_t  audio_rc;
    uint32_t samples;
    int64_t  t_atom_ms;
    int64_t  t_mosaico_ms;
    int64_t  t_synth_ms;
    char     origin[16];             /* "mosaico-play", "strum-fallback", "shaker", "keys", "drums", "coach" */
    char     chord[12];              /* Chord/note/drum label */
} hist_entry_t;

typedef struct {
    int8_t   frets[AG_NUM_STRINGS];
    uint8_t  base_fret;
    uint16_t stagger_ms;
    uint8_t  volume_pct;
    int64_t  due_ms;
    char     chord[12];
} coach_step_t;

/* ---- Linear memory buffers ------------------------------------------- */
static int16_t      g_pcm[SYNTH_SAMPLES];
static float        g_mix[SYNTH_SAMPLES];
static float        g_ks[KS_MAX_DELAY];
static uint8_t      g_req_buf[2048];
static char         g_out_buf[1536];
static char         g_log_buf[512];

/* ---- History ring buffer & coach playback queue ---------------------- */
static hist_entry_t g_hist[HIST_CAP];
static uint32_t     g_hist_write = 0u;
static uint32_t     g_hist_count = 0u;
static uint32_t     g_hist_seq = 0u;

static coach_step_t g_coach_q[COACH_QUEUE_CAP];
static uint32_t     g_coach_q_head = 0u;
static uint32_t     g_coach_q_len = 0u;

/* ---- Synth & protocol state ------------------------------------------ */
static uint32_t g_prng_state = 0xA16017A3u;

static uint8_t  g_calibrated = 0u;
static uint8_t  g_have_state = 0u;
static uint32_t g_state_seq = 0u;
static uint8_t  g_state_fret = 0u;
static uint8_t  g_state_mask = 0u;
static int32_t  g_state_x_mm = 0;
static int64_t  g_state_t_mos_ms = 0;
static int64_t  g_state_rx_ms = 0;
static int64_t  g_last_state_log_ms = -10000;

/* Pending strum fallback (if airguitar.strum arrives before airguitar.play) */
static uint8_t        g_pending_strum = 0u;
static ag_strum_msg_t g_pending_msg;
static int64_t        g_pending_rx_ms = 0;

/* Last received strum on local Mac clock (for true strum->play latency) */
static uint32_t g_last_strum_seq = 0u;
static int64_t  g_last_strum_rx_ms = 0;

/* Deduplication ring of recently played strum seqs */
static uint32_t g_played_seqs[DEDUP_RING_SIZE];
static uint8_t  g_played_valid[DEDUP_RING_SIZE];
static uint32_t g_played_head = 0u;

/* Telemetry counters & last played snapshot */
static uint32_t g_control_count = 0u;
static uint32_t g_state_count = 0u;
static uint32_t g_strum_count = 0u;
static uint32_t g_play_count = 0u;
static uint32_t g_guitar_count = 0u;
static uint32_t g_shaker_count = 0u;
static uint32_t g_keys_count = 0u;
static uint32_t g_drums_count = 0u;
static uint32_t g_player_count = 0u;
static uint32_t g_coach_count = 0u;
static uint32_t g_fallback_count = 0u;
static uint32_t g_dedup_count = 0u;
static uint32_t g_test_strum_count = 0u;

static uint32_t g_last_play_seq = 0u;
static uint8_t  g_last_play_inst = INST_GUITAR;
static uint8_t  g_last_play_fret = 0u;
static uint8_t  g_last_play_pressed_mask = 0u;
static uint8_t  g_last_play_mask = 0u;
static int32_t  g_last_play_x_mm = 0;
static int32_t  g_last_audio_rc = 0;
static uint32_t g_last_audio_samples = 0u;
static int32_t  g_last_synth_ms = 0;
static int64_t  g_last_t_atom_ms = 0;
static int64_t  g_last_t_mos_ms = 0;
static int64_t  g_last_play_rx_ms = 0;
static char     g_last_play_src[24] = "none";
static char     g_last_play_notes[96] = "none";

/* ---- Freestanding math & string helpers ------------------------------ */

static uint32_t xorshift32(void) {
    uint32_t x = g_prng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_prng_state = x ? x : 0x6D2B79F5u;
    return g_prng_state;
}

static float rand_bipolar(void) {
    int32_t r = (int32_t)(xorshift32() >> 8) - 8388608;
    return (float)r * (1.0f / 8388608.0f);
}

/* Fast sine for normalized phase p in [0, 1), accurate to < 0.0011, zero libm. */
static float fast_sin01(float p) {
    int32_t ip = (int32_t)p;
    p -= (float)ip;
    if (p < 0.0f) p += 1.0f;
    float t = p * 2.0f;
    float sgn = 1.0f;
    if (t >= 1.0f) {
        t -= 1.0f;
        sgn = -1.0f;
    }
    float y = 4.0f * t * (1.0f - t);
    y = y * (0.775f + 0.225f * y);
    return sgn * y;
}

/* Fast triangle wave for normalized phase p in [0, 1) -> [-1, 1]. */
static float fast_tri01(float p) {
    int32_t ip = (int32_t)p;
    p -= (float)ip;
    if (p < 0.0f) p += 1.0f;
    return p < 0.5f ? (4.0f * p - 1.0f) : (3.0f - 4.0f * p);
}

static const char* inst_name(uint8_t inst) {
    if (inst == INST_SHAKER) return "shaker";
    if (inst == INST_KEYS) return "keys";
    if (inst == INST_DRUMS) return "drums";
    return "guitar";
}

static uint32_t slen(const char* s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
}

static void scopy(char* dst, uint32_t cap, const char* src) {
    uint32_t i = 0u;
    if (cap == 0u) return;
    while (src[i] && i + 1u < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static char to_lower_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int str_eq_ci(const char* a, uint32_t alen, const char* lit) {
    uint32_t m = slen(lit);
    if (alen != m) return 0;
    for (uint32_t i = 0u; i < alen; i++) {
        if (to_lower_ch(a[i]) != to_lower_ch(lit[i])) return 0;
    }
    return 1;
}

static int path_eq(const char* p, uint32_t n, const char* lit) {
    uint32_t m = slen(lit);
    if (n != m) return 0;
    for (uint32_t i = 0u; i < n; i++) {
        if (p[i] != lit[i]) return 0;
    }
    return 1;
}

typedef struct {
    char*    buf;
    uint32_t cap;
    uint32_t len;
} str_builder_t;

static void sb_init(str_builder_t* sb, char* buf, uint32_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0u;
    if (cap > 0u) buf[0] = '\0';
}

static void sb_ch(str_builder_t* sb, char c) {
    if (sb->len + 1u < sb->cap) {
        sb->buf[sb->len++] = c;
        sb->buf[sb->len] = '\0';
    }
}

static void sb_str(str_builder_t* sb, const char* s) {
    while (*s) sb_ch(sb, *s++);
}

static void sb_u64(str_builder_t* sb, uint64_t v) {
    char tmp[24];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    while (n > 0u) sb_ch(sb, tmp[--n]);
}

static void sb_i64(str_builder_t* sb, int64_t v) {
    if (v < 0) {
        sb_ch(sb, '-');
        uint64_t mag = (uint64_t)(-(v + 1)) + 1u;
        sb_u64(sb, mag);
    } else {
        sb_u64(sb, (uint64_t)v);
    }
}

static void sb_freq1(str_builder_t* sb, float hz) {
    uint32_t tenths = (uint32_t)(hz * 10.0f + 0.5f);
    sb_u64(sb, tenths / 10u);
    sb_ch(sb, '.');
    sb_u64(sb, tenths % 10u);
}

/* ---- Query & JSON parsing helpers ------------------------------------ */

static int parse_query_str(const char* q, const char* qend, const char* key,
                           const char** out_val, uint32_t* out_len) {
    uint32_t klen = slen(key);
    const char* p = q;
    while (p < qend) {
        if (*p == '?' || *p == '&') p++;
        const char* seg = p;
        while (p < qend && *p != '&') p++;
        if ((uint32_t)(p - seg) > klen + 1u && seg[klen] == '=') {
            int match = 1;
            for (uint32_t i = 0u; i < klen; i++) {
                if (seg[i] != key[i]) { match = 0; break; }
            }
            if (match) {
                *out_val = seg + klen + 1u;
                *out_len = (uint32_t)(p - (seg + klen + 1u));
                return 1;
            }
        }
    }
    return 0;
}

static int parse_query_u32(const char* q, const char* qend, const char* key, uint32_t* out) {
    const char* v = 0;
    uint32_t vlen = 0u;
    if (!parse_query_str(q, qend, key, &v, &vlen) || vlen == 0u) return 0;
    if (v[0] < '0' || v[0] > '9') return 0;
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < vlen && v[i] >= '0' && v[i] <= '9'; i++) {
        acc = acc * 10u + (uint32_t)(v[i] - '0');
    }
    *out = acc;
    return 1;
}

static int json_get_str(const char* data, uint32_t len, const char* key,
                        const char** out_val, uint32_t* out_len) {
    if (!data || !key || len < 4u) return 0;
    uint32_t klen = slen(key);
    for (uint32_t i = 0u; i + klen + 3u < len; i++) {
        if (data[i] != '"') continue;
        uint32_t j = 0u;
        while (j < klen && data[i + 1u + j] == key[j]) j++;
        if (j != klen || data[i + 1u + klen] != '"') continue;
        uint32_t p = i + 2u + klen;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len || data[p] != ':') continue;
        p++;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len || data[p] != '"') return 0;
        p++;
        uint32_t start = p;
        while (p < len && data[p] != '"') p++;
        if (p >= len) return 0;
        *out_val = data + start;
        *out_len = p - start;
        return 1;
    }
    return 0;
}

static int json_get_array_slice(const char* data, uint32_t len, const char* key,
                                const char** out_val, uint32_t* out_len) {
    if (!data || !key || len < 4u) return 0;
    uint32_t klen = slen(key);
    for (uint32_t i = 0u; i + klen + 3u < len; i++) {
        if (data[i] != '"') continue;
        uint32_t j = 0u;
        while (j < klen && data[i + 1u + j] == key[j]) j++;
        if (j != klen || data[i + 1u + klen] != '"') continue;
        uint32_t p = i + 2u + klen;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len || data[p] != ':') continue;
        p++;
        while (p < len && (data[p] == ' ' || data[p] == '\t')) p++;
        if (p >= len || data[p] != '[') return 0;
        p++;
        uint32_t start = p;
        while (p < len && data[p] != ']') p++;
        if (p >= len) return 0;
        *out_val = data + start;
        *out_len = p - start;
        return 1;
    }
    return 0;
}

static int parse_frets_csv(const char* s, uint32_t len, int8_t out[AG_NUM_STRINGS]) {
    uint32_t idx = 0u;
    uint32_t p = 0u;
    for (uint32_t i = 0u; i < AG_NUM_STRINGS; i++) out[i] = -1;
    while (p < len && idx < AG_NUM_STRINGS) {
        while (p < len && (s[p] == ' ' || s[p] == '\t' || s[p] == '"' || s[p] == '\'')) p++;
        if (p >= len) break;
        if (s[p] == 'x' || s[p] == 'X') {
            out[idx++] = -1;
            p++;
        } else {
            int neg = 0;
            if (s[p] == '-') { neg = 1; p++; }
            else if (s[p] == '+') { p++; }
            if (p >= len || s[p] < '0' || s[p] > '9') return 0;
            int32_t v = 0;
            while (p < len && s[p] >= '0' && s[p] <= '9') {
                v = v * 10 + (int32_t)(s[p] - '0');
                p++;
            }
            if (neg) v = -v;
            if (v < 0) out[idx++] = -1;
            else out[idx++] = (int8_t)(v > (int32_t)AG_MAX_FRET ? (int32_t)AG_MAX_FRET : v);
        }
        while (p < len && s[p] != ',') p++;
        if (p < len && s[p] == ',') p++;
    }
    return idx > 0u ? 1 : 0;
}

static int parse_drum_pad_str(const char* s, uint32_t len, uint32_t* out_pad) {
    if (len == 0u) return 0;
    if (s[0] >= '0' && s[0] <= '7' && len == 1u) {
        *out_pad = (uint32_t)(s[0] - '0');
        return 1;
    }
    for (uint32_t p = 0u; p < AG_DRUM_NUM_PADS; p++) {
        if (str_eq_ci(s, len, ag_drum_name(p))) {
            *out_pad = p;
            return 1;
        }
    }
    if (str_eq_ci(s, len, "hihat") || str_eq_ci(s, len, "hat")) { *out_pad = AG_DRUM_CHH; return 1; }
    if (str_eq_ci(s, len, "tom-hi")) { *out_pad = AG_DRUM_TOM_HI; return 1; }
    if (str_eq_ci(s, len, "tom-lo") || str_eq_ci(s, len, "tom")) { *out_pad = AG_DRUM_TOM_LO; return 1; }
    return 0;
}

static int parse_keys_preset_str(const char* s, uint32_t len, uint32_t* out_preset) {
    if (len == 0u) return 0;
    if (s[0] >= '0' && s[0] <= '2' && len == 1u) {
        *out_preset = (uint32_t)(s[0] - '0');
        return 1;
    }
    for (uint32_t p = 0u; p < AG_KEYS_NUM_PRESETS; p++) {
        if (str_eq_ci(s, len, ag_keys_preset_name(p))) {
            *out_preset = p;
            return 1;
        }
    }
    if (str_eq_ci(s, len, "e-piano") || str_eq_ci(s, len, "rhodes")) { *out_preset = AG_KEYS_PRESET_EPIANO; return 1; }
    return 0;
}

static int resolve_chord_or_note(const char* name, uint32_t len,
                                 int8_t out_frets[AG_NUM_STRINGS], char out_label[12]) {
    typedef struct { const char* name; int8_t f[6]; } chord_preset_t;
    static const chord_preset_t kPresets[] = {
        { "Em",   {  0,  2,  2,  0,  0,  0 } },
        { "E",    {  0,  2,  2,  1,  0,  0 } },
        { "Emaj", {  0,  2,  2,  1,  0,  0 } },
        { "Am",   { -1,  0,  2,  2,  1,  0 } },
        { "A",    { -1,  0,  2,  2,  2,  0 } },
        { "Amaj", { -1,  0,  2,  2,  2,  0 } },
        { "C",    { -1,  3,  2,  0,  1,  0 } },
        { "Cmaj", { -1,  3,  2,  0,  1,  0 } },
        { "G",    {  3,  2,  0,  0,  0,  3 } },
        { "Gmaj", {  3,  2,  0,  0,  0,  3 } },
        { "D",    { -1, -1,  0,  2,  3,  2 } },
        { "Dmaj", { -1, -1,  0,  2,  3,  2 } },
        { "Dm",   { -1, -1,  0,  2,  3,  1 } },
        { "F",    {  1,  3,  3,  2,  1,  1 } },
        { "Fmaj", {  1,  3,  3,  2,  1,  1 } },
        { "Bm",   { -1,  2,  4,  4,  3,  2 } },
        { "E7",   {  0,  2,  0,  1,  0,  0 } },
        { "A7",   { -1,  0,  2,  0,  2,  0 } },
        { "G7",   {  3,  2,  0,  0,  0,  1 } },
        { "D7",   { -1, -1,  0,  2,  1,  2 } },
        { "C7",   { -1,  3,  2,  3,  1,  0 } },
        { "open", {  0,  0,  0,  0,  0,  0 } },
    };

    while (len > 0u && (name[0] == ' ' || name[0] == '\t' || name[0] == '"')) { name++; len--; }
    while (len > 0u && (name[len - 1u] == ' ' || name[len - 1u] == '\t' || name[len - 1u] == '"')) len--;
    if (len == 0u) return 0;

    for (uint32_t i = 0u; i < (uint32_t)(sizeof(kPresets) / sizeof(kPresets[0])); i++) {
        if (str_eq_ci(name, len, kPresets[i].name)) {
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) out_frets[s] = kPresets[i].f[s];
            scopy(out_label, 12u, kPresets[i].name);
            return 1;
        }
    }

    if (len >= 2u && len <= 3u) {
        char pc = to_lower_ch(name[0]);
        int32_t semi = -1;
        if (pc == 'c') semi = 0;
        else if (pc == 'd') semi = 2;
        else if (pc == 'e') semi = 4;
        else if (pc == 'f') semi = 5;
        else if (pc == 'g') semi = 7;
        else if (pc == 'a') semi = 9;
        else if (pc == 'b') semi = 11;
        if (semi >= 0) {
            uint32_t pos = 1u;
            if (pos < len && (name[pos] == '#' || name[pos] == 's')) { semi++; pos++; }
            else if (pos < len && name[pos] == 'b' && pos + 1u < len) { semi--; pos++; }
            if (pos + 1u == len && name[pos] >= '1' && name[pos] <= '6') {
                int32_t oct = (int32_t)(name[pos] - '0');
                int32_t midi = (oct + 1) * 12 + semi;
                int32_t best_s = -1;
                int32_t best_f = 99;
                for (int32_t s = 0; s < (int32_t)AG_NUM_STRINGS; s++) {
                    int32_t f = midi - (int32_t)AG_OPEN_MIDI[s];
                    if (f >= 0 && f <= (int32_t)AG_MAX_FRET && f < best_f) {
                        best_f = f;
                        best_s = s;
                    }
                }
                if (best_s >= 0) {
                    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) out_frets[s] = -1;
                    out_frets[best_s] = (int8_t)best_f;
                    uint32_t cp = len < 11u ? len : 11u;
                    for (uint32_t k = 0u; k < cp; k++) out_label[k] = name[k];
                    out_label[cp] = '\0';
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* ---- Deduplication & history ring helpers ---------------------------- */

static int seq_already_played(uint32_t seq) {
    for (uint32_t i = 0u; i < DEDUP_RING_SIZE; i++) {
        if (g_played_valid[i] && g_played_seqs[i] == seq) return 1;
    }
    return 0;
}

static void mark_seq_played(uint32_t seq) {
    g_played_seqs[g_played_head] = seq;
    g_played_valid[g_played_head] = 1u;
    g_played_head = (g_played_head + 1u) % DEDUP_RING_SIZE;
}

static void push_history(const hist_entry_t* e) {
    g_hist[g_hist_write] = *e;
    g_hist_write = (g_hist_write + 1u) % HIST_CAP;
    if (g_hist_count < HIST_CAP) g_hist_count++;
}

static void finalize_pcm(uint32_t n, float norm_gain) {
    for (uint32_t i = 0u; i < n; i++) {
        float x = g_mix[i] * norm_gain;
        float ax = x < 0.0f ? -x : x;
        float y = x / (1.0f + 0.35f * ax);
        if (y > 0.98f) y = 0.98f;
        else if (y < -0.98f) y = -0.98f;
        int32_t s = (int32_t)(y * 30000.0f);
        if (s > 32767) s = 32767;
        else if (s < -32767) s = -32767;
        g_pcm[i] = (int16_t)s;
    }
}

/* ---- 1. Guitar: Karplus-Strong plucked string synthesizer ------------ */

static void ks_add_pluck(float freq_hz, uint32_t start, uint32_t total_samples,
                         float gain, float decay, float bright) {
    if (freq_hz < 65.0f || start >= total_samples) return;

    float exact_period = (float)SYNTH_RATE / freq_hz;
    float delay_minus_lp = exact_period - 0.5f * (1.0f - bright);
    if (delay_minus_lp < 6.0f) delay_minus_lp = 6.0f;

    uint32_t L = (uint32_t)delay_minus_lp;
    if (L >= KS_MAX_DELAY - 1u) L = KS_MAX_DELAY - 2u;
    float frac = delay_minus_lp - (float)L;
    if (frac < 0.05f && L > 6u) {
        L--;
        frac += 1.0f;
    }
    float ap_c = (1.0f - frac) / (1.0f + frac);
    if (ap_c > 0.92f) ap_c = 0.92f;
    if (ap_c < -0.92f) ap_c = -0.92f;

    float lp_exc = 0.0f;
    float mean = 0.0f;
    for (uint32_t i = 0u; i < L; i++) {
        float n = rand_bipolar();
        lp_exc = 0.58f * n + 0.42f * lp_exc;
        g_ks[i] = lp_exc;
        mean += lp_exc;
    }
    mean /= (float)L;
    for (uint32_t i = 0u; i < L; i++) g_ks[i] -= mean;

    uint32_t pick = L / 5u;
    if (pick >= 2u && pick < L) {
        for (uint32_t i = L; i > pick; i--) {
            g_ks[i - 1u] -= 0.45f * g_ks[i - 1u - pick];
        }
    }

    uint32_t count = total_samples - start;
    uint32_t idx = 0u;
    float prev_s = g_ks[L - 1u];
    float ap_x_prev = 0.0f;
    float ap_y_prev = 0.0f;
    const float w_cur = 0.5f + 0.5f * bright;
    const float w_prev = 0.5f - 0.5f * bright;
    const uint32_t attack_len = 36u;
    const uint32_t release_len = 1320u;

    for (uint32_t i = 0u; i < count; i++) {
        float cur = g_ks[idx];
        float filtered = decay * (w_cur * cur + w_prev * prev_s);
        prev_s = cur;

        float ap_y = ap_c * (filtered - ap_y_prev) + ap_x_prev;
        ap_x_prev = filtered;
        ap_y_prev = ap_y;

        g_ks[idx] = ap_y;
        idx++;
        if (idx >= L) idx = 0u;

        float env = gain;
        if (i < attack_len) {
            env *= (float)i * (1.0f / (float)attack_len);
        } else if (i + release_len > count) {
            env *= (float)(count - i) * (1.0f / (float)release_len);
        }
        g_mix[start + i] += cur * env;
    }
}

static void format_frets_notes(const int8_t frets[AG_NUM_STRINGS], char* out, uint32_t cap) {
    str_builder_t sb;
    sb_init(&sb, out, cap);
    int first = 1;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (frets[s] < 0) continue;
        if (!first) sb_ch(&sb, ',');
        first = 0;
        char note[5];
        uint32_t f = (uint32_t)frets[s];
        (void)ag_note_name(s, f, note);
        sb_str(&sb, note);
        sb_ch(&sb, ':');
        sb_freq1(&sb, ag_string_freq_hz(s, f));
        sb_str(&sb, "Hz");
    }
    if (first) sb_str(&sb, "none");
}

static int32_t play_frets_chord(uint8_t source, const char* origin, const char* chord_label,
                                uint32_t strum_seq, uint8_t calibrated, uint8_t base_fret,
                                uint8_t pressed_mask, const int8_t frets_in[AG_NUM_STRINGS],
                                int32_t x_mm, uint16_t stagger_ms, uint8_t volume_pct,
                                int64_t t_atom_ms, int64_t t_mos_ms, hist_entry_t* out_entry) {
    int8_t frets[AG_NUM_STRINGS];
    uint8_t play_mask = 0u;
    uint32_t active_count = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (frets_in[s] < 0) {
            frets[s] = -1;
        } else {
            int8_t f = frets_in[s] > (int8_t)AG_MAX_FRET ? (int8_t)AG_MAX_FRET : frets_in[s];
            frets[s] = f;
            play_mask |= (uint8_t)(1u << s);
            active_count++;
        }
    }
    if (active_count == 0u) {
        int8_t bf = base_fret > AG_MAX_FRET ? (int8_t)AG_MAX_FRET : (int8_t)base_fret;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) frets[s] = bf;
        play_mask = AG_ALL_STRINGS_MASK;
        active_count = AG_NUM_STRINGS;
    }
    if (stagger_ms > MAX_STAGGER_MS) stagger_ms = MAX_STAGGER_MS;
    if (volume_pct == 0u || volume_pct > 100u) volume_pct = 100u;

    int64_t t_start = k32_time_ms();
    for (uint32_t i = 0u; i < SYNTH_SAMPLES; i++) g_mix[i] = 0.0f;

    static const float kDecay[AG_NUM_STRINGS]  = { 0.9966f, 0.9962f, 0.9956f, 0.9948f, 0.9938f, 0.9926f };
    static const float kBright[AG_NUM_STRINGS] = { 0.14f,   0.18f,   0.22f,   0.26f,   0.30f,   0.34f   };
    static const float kGain[AG_NUM_STRINGS]   = { 1.05f,   1.00f,   0.96f,   0.92f,   0.88f,   0.85f   };
    static const float kNorm[AG_NUM_STRINGS + 1u] = { 1.0f, 1.35f, 1.02f, 0.86f, 0.76f, 0.69f, 0.64f };

    uint32_t stagger_samples = ((uint32_t)stagger_ms * SYNTH_RATE) / 1000u;
    if (active_count > 1u) {
        uint32_t max_stagger = (SYNTH_SAMPLES - (SYNTH_RATE * 240u / 1000u)) / (active_count - 1u);
        if (stagger_samples > max_stagger) stagger_samples = max_stagger;
    }

    uint32_t active_idx = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (frets[s] < 0) continue;
        uint32_t f = (uint32_t)frets[s];
        float freq = ag_string_freq_hz(s, f);
        uint32_t offset = active_idx * stagger_samples;
        float decay = kDecay[s] - (float)f * 0.00018f;
        if (decay < 0.986f) decay = 0.986f;
        ks_add_pluck(freq, offset, SYNTH_SAMPLES, kGain[s], decay, kBright[s]);
        active_idx++;
    }

    finalize_pcm(SYNTH_SAMPLES, kNorm[active_idx <= AG_NUM_STRINGS ? active_idx : AG_NUM_STRINGS]);

    int64_t t_synth_done = k32_time_ms();
    int32_t synth_ms = (int32_t)(t_synth_done - t_start);
    int32_t audio_rc = k32_audio_play(g_pcm, SYNTH_SAMPLES, SYNTH_RATE, volume_pct);

    int32_t latency_ms = synth_ms;
    if (source == SRC_PLAYER && strum_seq != 0u && g_last_strum_seq == strum_seq && g_last_strum_rx_ms > 0) {
        latency_ms = (int32_t)(t_start - g_last_strum_rx_ms);
    }

    char raw_names[32];
    char notes_str[96];
    (void)ag_format_strings_mask(pressed_mask, raw_names, sizeof raw_names);
    format_frets_notes(frets, notes_str, sizeof notes_str);

    g_hist_seq++;
    g_play_count++;
    g_guitar_count++;
    if (source == SRC_PLAYER) g_player_count++;
    else g_coach_count++;

    hist_entry_t entry;
    entry.seq = g_hist_seq;
    entry.strum_seq = strum_seq;
    entry.source = source;
    entry.instrument = INST_GUITAR;
    entry.calibrated = calibrated ? 1u : 0u;
    entry.fret = base_fret;
    entry.pressed_mask = pressed_mask;
    entry.strings_mask = play_mask;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) entry.frets[s] = frets[s];
    entry.vel = volume_pct;
    entry.meta_a = 0u;
    entry.meta_b = 0u;
    entry.stagger_ms = stagger_ms;
    entry.x_mm = x_mm;
    entry.latency_ms = latency_ms;
    entry.synth_ms = synth_ms;
    entry.audio_rc = audio_rc;
    entry.samples = SYNTH_SAMPLES;
    entry.t_atom_ms = t_atom_ms;
    entry.t_mosaico_ms = t_mos_ms;
    entry.t_synth_ms = t_start;
    scopy(entry.origin, sizeof entry.origin, origin);
    scopy(entry.chord, sizeof entry.chord, chord_label ? chord_label : "");
    push_history(&entry);
    if (out_entry) *out_entry = entry;

    g_last_play_seq = strum_seq ? strum_seq : g_hist_seq;
    g_last_play_inst = INST_GUITAR;
    g_last_play_fret = base_fret;
    g_last_play_pressed_mask = pressed_mask;
    g_last_play_mask = play_mask;
    g_last_play_x_mm = x_mm;
    g_last_audio_rc = audio_rc;
    g_last_audio_samples = SYNTH_SAMPLES;
    g_last_synth_ms = synth_ms;
    g_last_t_atom_ms = t_atom_ms;
    g_last_t_mos_ms = t_mos_ms;
    g_last_play_rx_ms = t_start;
    scopy(g_last_play_src, sizeof g_last_play_src, origin);
    scopy(g_last_play_notes, sizeof g_last_play_notes, notes_str);

    const char* mode = (source == SRC_COACH && chord_label && chord_label[0])
                           ? "chord"
                           : (pressed_mask != 0u ? "pressed" : "all-open");

    str_builder_t lg;
    sb_init(&lg, g_log_buf, sizeof g_log_buf);
    sb_str(&lg, "[synth] t="); sb_i64(&lg, t_start); sb_str(&lg, "ms");
    sb_str(&lg, " ev=play instrument=guitar source="); sb_str(&lg, source == SRC_PLAYER ? "player" : "coach");
    sb_str(&lg, " src="); sb_str(&lg, origin);
    sb_str(&lg, " seq="); sb_u64(&lg, strum_seq ? strum_seq : g_hist_seq);
    if (chord_label && chord_label[0]) {
        sb_str(&lg, " chord="); sb_str(&lg, chord_label);
    }
    sb_str(&lg, " t_atom="); sb_i64(&lg, t_atom_ms); sb_str(&lg, "ms");
    sb_str(&lg, " t_mos="); sb_i64(&lg, t_mos_ms); sb_str(&lg, "ms");
    sb_str(&lg, " dt_rx="); sb_i64(&lg, latency_ms); sb_str(&lg, "ms");
    sb_str(&lg, " cal="); sb_u64(&lg, calibrated ? 1u : 0u);
    sb_str(&lg, " fret="); sb_u64(&lg, base_fret);
    sb_str(&lg, " x_mm="); sb_i64(&lg, x_mm);
    sb_str(&lg, " pressed_mask="); sb_u64(&lg, pressed_mask);
    sb_ch(&lg, '('); sb_str(&lg, raw_names); sb_ch(&lg, ')');
    sb_str(&lg, " play_mask="); sb_u64(&lg, play_mask);
    sb_str(&lg, " mode="); sb_str(&lg, mode);
    sb_str(&lg, " notes=["); sb_str(&lg, notes_str); sb_ch(&lg, ']');
    sb_str(&lg, " audio_rc="); sb_i64(&lg, audio_rc);
    sb_str(&lg, " samples="); sb_u64(&lg, SYNTH_SAMPLES);
    sb_str(&lg, " synth_ms="); sb_i64(&lg, synth_ms);
    k32_log(lg.buf, lg.len);

    return audio_rc;
}

static int32_t play_guitar_strum(uint8_t source, const char* origin, uint32_t seq,
                                 uint8_t calibrated, uint8_t fret, uint8_t raw_mask,
                                 int32_t x_mm, int64_t t_atom_ms, int64_t t_mos_ms) {
    if (fret > AG_MAX_FRET) fret = AG_MAX_FRET;
    raw_mask &= AG_ALL_STRINGS_MASK;
    uint8_t play_mask = raw_mask != 0u ? raw_mask : AG_ALL_STRINGS_MASK;
    int8_t frets[AG_NUM_STRINGS];
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        frets[s] = (play_mask & (1u << s)) ? (int8_t)fret : -1;
    }
    return play_frets_chord(source, origin, "", seq, calibrated, fret, raw_mask,
                            frets, x_mm, DEFAULT_STAGGER_MS, 100u,
                            t_atom_ms, t_mos_ms, 0);
}

/* ---- 2. Shaker: Studio egg-shaker / cabasa burst --------------------- */

static int32_t play_shaker(uint8_t source, const char* origin, uint32_t dev_seq,
                           uint8_t vel, uint8_t accent, int64_t t_dev_ms,
                           hist_entry_t* out_entry) {
    vel = ag_clamp_vel(vel);
    accent = accent ? 1u : 0u;
    int64_t t_start = k32_time_ms();

    /* Accented forward shake: crisp 85 ms; soft back shake: gentle 62 ms */
    uint32_t n = accent ? 1874u : 1367u;
    uint32_t attack = accent ? 220u : 360u;    /* 10 ms sharp vs 16 ms soft swell */
    float decay_k = accent ? 5.6f : 6.4f;
    float hp_coef = accent ? 0.62f : 0.48f;
    float lp_coef = accent ? 0.78f : 0.60f;
    float level = (accent ? 0.92f : 0.62f) * (0.30f + 0.70f * ((float)vel / 100.0f));

    float x_prev = 0.0f, hp1 = 0.0f, hp1_prev = 0.0f, hp2 = 0.0f, lp = 0.0f;
    const float inv_n = 1.0f / (float)n;
    const float inv_sr = 1.0f / (float)SYNTH_RATE;

    for (uint32_t i = 0u; i < n; i++) {
        float x = rand_bipolar();
        /* 2-stage high-pass + gentle top-end polish for natural bead hiss */
        hp1 = (x - x_prev) + hp_coef * hp1;
        x_prev = x;
        hp2 = (hp1 - hp1_prev) + (hp_coef * 0.75f) * hp2;
        hp1_prev = hp1;
        lp = lp_coef * hp2 + (1.0f - lp_coef) * lp;

        float env;
        if (i < attack) {
            float u = (float)i / (float)attack;
            env = u * u;
        } else {
            float u = (float)(i - attack) * inv_n;
            env = k32_expf(-decay_k * u);
        }
        /* Subtle bead-rattle micro-envelope */
        float rattle = 0.84f + 0.16f * fast_sin01((float)i * inv_sr * (accent ? 115.0f : 82.0f));
        if (i + 120u > n) {
            env *= (float)(n - i) * (1.0f / 120.0f);
        }
        g_mix[i] = lp * env * rattle * level;
    }

    finalize_pcm(n, 0.85f);
    int32_t synth_ms = (int32_t)(k32_time_ms() - t_start);
    int32_t audio_rc = k32_audio_play(g_pcm, n, SYNTH_RATE, 95u);

    g_hist_seq++;
    g_play_count++;
    g_shaker_count++;
    if (source == SRC_PLAYER) g_player_count++;
    else g_coach_count++;

    hist_entry_t entry;
    entry.seq = g_hist_seq;
    entry.strum_seq = dev_seq;
    entry.source = source;
    entry.instrument = INST_SHAKER;
    entry.calibrated = g_calibrated;
    entry.fret = 0u;
    entry.pressed_mask = 0u;
    entry.strings_mask = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) entry.frets[s] = -1;
    entry.vel = vel;
    entry.meta_a = accent;
    entry.meta_b = 0u;
    entry.stagger_ms = (uint16_t)(accent ? 85u : 62u);
    entry.x_mm = 0;
    entry.latency_ms = synth_ms;
    entry.synth_ms = synth_ms;
    entry.audio_rc = audio_rc;
    entry.samples = n;
    entry.t_atom_ms = t_dev_ms;
    entry.t_mosaico_ms = 0;
    entry.t_synth_ms = t_start;
    scopy(entry.origin, sizeof entry.origin, origin);
    scopy(entry.chord, sizeof entry.chord, accent ? "accent" : "soft");
    push_history(&entry);
    if (out_entry) *out_entry = entry;

    g_last_play_seq = dev_seq ? dev_seq : g_hist_seq;
    g_last_play_inst = INST_SHAKER;
    g_last_audio_rc = audio_rc;
    g_last_audio_samples = n;
    g_last_synth_ms = synth_ms;
    g_last_play_rx_ms = t_start;
    scopy(g_last_play_src, sizeof g_last_play_src, origin);
    scopy(g_last_play_notes, sizeof g_last_play_notes, accent ? "shaker:accent" : "shaker:soft");

    str_builder_t lg;
    sb_init(&lg, g_log_buf, sizeof g_log_buf);
    sb_str(&lg, "[synth] t="); sb_i64(&lg, t_start); sb_str(&lg, "ms");
    sb_str(&lg, " ev=shaker instrument=shaker source="); sb_str(&lg, source == SRC_PLAYER ? "player" : "coach");
    sb_str(&lg, " seq="); sb_u64(&lg, dev_seq ? dev_seq : g_hist_seq);
    sb_str(&lg, " accent="); sb_u64(&lg, accent);
    sb_str(&lg, " vel="); sb_u64(&lg, vel);
    sb_str(&lg, " samples="); sb_u64(&lg, n);
    sb_str(&lg, " synth_ms="); sb_i64(&lg, synth_ms);
    sb_str(&lg, " audio_rc="); sb_i64(&lg, audio_rc);
    k32_log(lg.buf, lg.len);

    return audio_rc;
}

/* ---- 3. Keys: E-Piano / Analog Synth / Drawbar Organ ----------------- */

static int32_t play_keys(uint8_t source, const char* origin, uint32_t dev_seq,
                         uint8_t midi, uint8_t vel, uint8_t preset, uint16_t dur_ms,
                         int64_t t_dev_ms, hist_entry_t* out_entry) {
    if (midi < AG_MIDI_MIN) midi = AG_MIDI_MIN;
    if (midi > AG_MIDI_MAX) midi = AG_MIDI_MAX;
    vel = ag_clamp_vel(vel);
    if (preset >= AG_KEYS_NUM_PRESETS) preset = AG_KEYS_PRESET_EPIANO;
    if (dur_ms < 180u) dur_ms = 180u;
    if (dur_ms > 950u) dur_ms = 950u;

    int64_t t_start = k32_time_ms();
    uint32_t n = ((uint32_t)dur_ms * SYNTH_RATE) / 1000u;
    if (n > SYNTH_SAMPLES) n = SYNTH_SAMPLES;

    float f0 = ag_midi_freq_hz(midi);
    float vgain = 0.35f + 0.65f * ((float)vel / 100.0f);
    const float inv_sr = 1.0f / (float)SYNTH_RATE;
    const float nyq = 10400.0f;

    if (preset == AG_KEYS_PRESET_EPIANO) {
        /* Rhodes-style electric piano: warm fundamental + bell tine overtones + tremolo */
        float ph1 = 0.0f, ph2 = 0.0f, ph3 = 0.0f, ph7 = 0.0f, ph_trem = 0.0f;
        float inc1 = f0 * inv_sr;
        float inc2 = (f0 * 2.0f < nyq) ? (f0 * 2.0f * inv_sr) : 0.0f;
        float inc3 = (f0 * 3.0f < nyq) ? (f0 * 3.0f * inv_sr) : 0.0f;
        float inc7 = (f0 * 7.0f < nyq) ? (f0 * 7.0f * inv_sr) : 0.0f;
        float inc_tr = 5.5f * inv_sr;
        uint32_t att = 48u;
        uint32_t rel = 1100u;
        float tine_amp = 0.14f + 0.22f * ((float)vel / 100.0f);

        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float e1 = k32_expf(-3.8f * t);
            float e2 = k32_expf(-6.8f * t);
            float e3 = k32_expf(-11.0f * t);
            float e7 = k32_expf(-36.0f * t);
            float s = e1 * fast_sin01(ph1);
            if (inc2 > 0.0f) s += 0.28f * e2 * fast_sin01(ph2);
            if (inc3 > 0.0f) s += 0.11f * e3 * fast_sin01(ph3);
            if (inc7 > 0.0f) s += tine_amp * e7 * fast_sin01(ph7);
            float trem = 1.0f - 0.08f * fast_sin01(ph_trem);

            float env = vgain * trem;
            if (i < att) env *= (float)i * (1.0f / (float)att);
            if (i + rel > n) env *= (float)(n - i) * (1.0f / (float)rel);
            g_mix[i] = s * env * 0.85f;

            ph1 += inc1; if (ph1 >= 1.0f) ph1 -= 1.0f;
            ph2 += inc2; if (ph2 >= 1.0f) ph2 -= 1.0f;
            ph3 += inc3; if (ph3 >= 1.0f) ph3 -= 1.0f;
            ph7 += inc7; if (ph7 >= 1.0f) ph7 -= 1.0f;
            ph_trem += inc_tr; if (ph_trem >= 1.0f) ph_trem -= 1.0f;
        }
    } else if (preset == AG_KEYS_PRESET_SYNTH) {
        /* Detuned dual sawtooth + triangle lead with smooth 1-pole LP filter envelope */
        float ph_a = 0.0f, ph_b = 0.17f, ph_sub = 0.0f;
        float inc_a = f0 * 0.9965f * inv_sr;
        float inc_b = f0 * 1.0035f * inv_sr;
        float inc_s = f0 * inv_sr;
        float lp = 0.0f;
        uint32_t att = 90u;
        uint32_t rel = 1320u;

        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float saw_a = 2.0f * ph_a - 1.0f;
            float saw_b = 2.0f * ph_b - 1.0f;
            float tri = fast_tri01(ph_sub);
            float raw = 0.42f * saw_a + 0.42f * saw_b + 0.28f * tri;

            /* Bright attack filter sweep settling to warm sustain */
            float alpha = 0.16f + 0.44f * k32_expf(-9.5f * t);
            lp += alpha * (raw - lp);

            float env = vgain * (0.62f + 0.38f * k32_expf(-2.6f * t));
            if (i < att) env *= (float)i * (1.0f / (float)att);
            if (i + rel > n) env *= (float)(n - i) * (1.0f / (float)rel);
            g_mix[i] = lp * env * 0.92f;

            ph_a += inc_a; if (ph_a >= 1.0f) ph_a -= 1.0f;
            ph_b += inc_b; if (ph_b >= 1.0f) ph_b -= 1.0f;
            ph_sub += inc_s; if (ph_sub >= 1.0f) ph_sub -= 1.0f;
        }
    } else {
        /* Hammond drawbar organ: 1x + 2x + 3x + 4x + 6x + percussive key-click */
        float ph1 = 0.0f, ph2 = 0.0f, ph3 = 0.0f, ph4 = 0.0f, ph6 = 0.0f;
        float inc1 = f0 * inv_sr;
        float inc2 = (f0 * 2.0f < nyq) ? (f0 * 2.0f * inv_sr) : 0.0f;
        float inc3 = (f0 * 3.0f < nyq) ? (f0 * 3.0f * inv_sr) : 0.0f;
        float inc4 = (f0 * 4.0f < nyq) ? (f0 * 4.0f * inv_sr) : 0.0f;
        float inc6 = (f0 * 6.0f < nyq) ? (f0 * 6.0f * inv_sr) : 0.0f;
        uint32_t att = 55u;
        uint32_t rel = 660u;
        float prev_n = 0.0f;

        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float s = 0.55f * fast_sin01(ph1);
            if (inc2 > 0.0f) s += 0.36f * fast_sin01(ph2);
            if (inc3 > 0.0f) s += (0.22f + 0.18f * k32_expf(-32.0f * t)) * fast_sin01(ph3);
            if (inc4 > 0.0f) s += 0.18f * fast_sin01(ph4);
            if (inc6 > 0.0f) s += 0.09f * fast_sin01(ph6);

            /* Crisp 4 ms Hammond key-click transient */
            if (i < 96u) {
                float rn = rand_bipolar();
                float click = (rn - prev_n) * (1.0f - (float)i * (1.0f / 96.0f));
                prev_n = rn;
                s += 0.24f * click;
            }

            float env = vgain;
            if (i < att) env *= (float)i * (1.0f / (float)att);
            if (i + rel > n) env *= (float)(n - i) * (1.0f / (float)rel);
            g_mix[i] = s * env * 0.78f;

            ph1 += inc1; if (ph1 >= 1.0f) ph1 -= 1.0f;
            ph2 += inc2; if (ph2 >= 1.0f) ph2 -= 1.0f;
            ph3 += inc3; if (ph3 >= 1.0f) ph3 -= 1.0f;
            ph4 += inc4; if (ph4 >= 1.0f) ph4 -= 1.0f;
            ph6 += inc6; if (ph6 >= 1.0f) ph6 -= 1.0f;
        }
    }

    finalize_pcm(n, 0.90f);
    int32_t synth_ms = (int32_t)(k32_time_ms() - t_start);
    int32_t audio_rc = k32_audio_play(g_pcm, n, SYNTH_RATE, 95u);

    char note_buf[5];
    (void)ag_midi_note_name(midi, note_buf);
    const char* pname = ag_keys_preset_name(preset);

    g_hist_seq++;
    g_play_count++;
    g_keys_count++;
    if (source == SRC_PLAYER) g_player_count++;
    else g_coach_count++;

    hist_entry_t entry;
    entry.seq = g_hist_seq;
    entry.strum_seq = dev_seq;
    entry.source = source;
    entry.instrument = INST_KEYS;
    entry.calibrated = g_calibrated;
    entry.fret = 0u;
    entry.pressed_mask = 0u;
    entry.strings_mask = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) entry.frets[s] = -1;
    entry.vel = vel;
    entry.meta_a = midi;
    entry.meta_b = preset;
    entry.stagger_ms = dur_ms;
    entry.x_mm = 0;
    entry.latency_ms = synth_ms;
    entry.synth_ms = synth_ms;
    entry.audio_rc = audio_rc;
    entry.samples = n;
    entry.t_atom_ms = t_dev_ms;
    entry.t_mosaico_ms = 0;
    entry.t_synth_ms = t_start;
    scopy(entry.origin, sizeof entry.origin, origin);
    scopy(entry.chord, sizeof entry.chord, note_buf);
    push_history(&entry);
    if (out_entry) *out_entry = entry;

    g_last_play_seq = dev_seq ? dev_seq : g_hist_seq;
    g_last_play_inst = INST_KEYS;
    g_last_audio_rc = audio_rc;
    g_last_audio_samples = n;
    g_last_synth_ms = synth_ms;
    g_last_play_rx_ms = t_start;
    scopy(g_last_play_src, sizeof g_last_play_src, origin);
    {
        str_builder_t nb;
        sb_init(&nb, g_last_play_notes, sizeof g_last_play_notes);
        sb_str(&nb, note_buf); sb_ch(&nb, ':'); sb_freq1(&nb, f0);
        sb_str(&nb, "Hz("); sb_str(&nb, pname); sb_ch(&nb, ')');
    }

    str_builder_t lg;
    sb_init(&lg, g_log_buf, sizeof g_log_buf);
    sb_str(&lg, "[synth] t="); sb_i64(&lg, t_start); sb_str(&lg, "ms");
    sb_str(&lg, " ev=keys instrument=keys source="); sb_str(&lg, source == SRC_PLAYER ? "player" : "coach");
    sb_str(&lg, " seq="); sb_u64(&lg, dev_seq ? dev_seq : g_hist_seq);
    sb_str(&lg, " midi="); sb_u64(&lg, midi);
    sb_str(&lg, " note="); sb_str(&lg, note_buf);
    sb_str(&lg, " freq="); sb_freq1(&lg, f0); sb_str(&lg, "Hz");
    sb_str(&lg, " preset="); sb_str(&lg, pname);
    sb_str(&lg, " vel="); sb_u64(&lg, vel);
    sb_str(&lg, " dur="); sb_u64(&lg, dur_ms); sb_str(&lg, "ms");
    sb_str(&lg, " samples="); sb_u64(&lg, n);
    sb_str(&lg, " synth_ms="); sb_i64(&lg, synth_ms);
    sb_str(&lg, " audio_rc="); sb_i64(&lg, audio_rc);
    k32_log(lg.buf, lg.len);

    return audio_rc;
}

/* ---- 4. Drums: Punchy 8-pad analog drum kit -------------------------- */

static int32_t play_drum(uint8_t source, const char* origin, uint32_t dev_seq,
                         uint8_t pad, uint8_t vel, int64_t t_dev_ms,
                         hist_entry_t* out_entry) {
    if (pad >= AG_DRUM_NUM_PADS) pad = AG_DRUM_KICK;
    vel = ag_clamp_vel(vel);

    int64_t t_start = k32_time_ms();
    float vgain = 0.35f + 0.65f * ((float)vel / 100.0f);
    const float inv_sr = 1.0f / (float)SYNTH_RATE;
    uint32_t n = 4851u;

    if (pad == AG_DRUM_KICK) {
        /* Kick: pitch-swept sine 155 -> 46 Hz + beater click (~220 ms) */
        n = 4851u;
        float ph = 0.0f, ph_c = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float freq = 46.0f + 109.0f * k32_expf(-36.0f * t);
            float body = fast_sin01(ph) * k32_expf(-13.5f * t);
            float click = (i < 160u) ? (0.45f * (fast_sin01(ph_c) + 0.5f * rand_bipolar()) * k32_expf(-320.0f * t)) : 0.0f;
            float s = (1.15f * body + click) * vgain;
            if (i + 180u > n) s *= (float)(n - i) * (1.0f / 180.0f);
            g_mix[i] = s;
            ph += freq * inv_sr; if (ph >= 1.0f) ph -= 1.0f;
            ph_c += 1750.0f * inv_sr; if (ph_c >= 1.0f) ph_c -= 1.0f;
        }
    } else if (pad == AG_DRUM_SNARE) {
        /* Snare: 195 Hz shell body + snappy bandpass snare wire burst (~180 ms) */
        n = 3969u;
        float ph = 0.0f, x_prev = 0.0f, hp = 0.0f, lp = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float freq = 185.0f + 42.0f * k32_expf(-40.0f * t);
            float body = 0.72f * fast_sin01(ph) * k32_expf(-24.0f * t);
            float rn = rand_bipolar();
            hp = (rn - x_prev) + 0.55f * hp;
            x_prev = rn;
            lp = 0.65f * hp + 0.35f * lp;
            float wires = 0.78f * lp * k32_expf(-16.5f * t);
            float s = (body + wires) * vgain;
            if (i + 140u > n) s *= (float)(n - i) * (1.0f / 140.0f);
            g_mix[i] = s;
            ph += freq * inv_sr; if (ph >= 1.0f) ph -= 1.0f;
        }
    } else if (pad == AG_DRUM_CHH || pad == AG_DRUM_OHH) {
        /* Hi-Hats: metallic inharmonic partials + crisp high-pass noise */
        int is_open = (pad == AG_DRUM_OHH);
        n = is_open ? 5292u : 992u;   /* 240 ms vs 45 ms */
        float dec = is_open ? 11.5f : 74.0f;
        float p1 = 0.0f, p2 = 0.0f, p3 = 0.0f, p4 = 0.0f;
        float x_prev = 0.0f, hp1 = 0.0f, hp1_prev = 0.0f, hp2 = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float rn = rand_bipolar();
            hp1 = (rn - x_prev) + 0.70f * hp1;
            x_prev = rn;
            hp2 = (hp1 - hp1_prev) + 0.55f * hp2;
            hp1_prev = hp1;

            float metal = 0.25f * ((p1 < 0.5f ? 1.0f : -1.0f) +
                                   (p2 < 0.5f ? 1.0f : -1.0f) +
                                   (p3 < 0.5f ? 1.0f : -1.0f) +
                                   (p4 < 0.5f ? 1.0f : -1.0f));
            float env = k32_expf(-dec * t) * vgain * (is_open ? 0.62f : 0.72f);
            if (i + 120u > n) env *= (float)(n - i) * (1.0f / 120.0f);
            g_mix[i] = (0.55f * hp2 + 0.35f * metal) * env;

            p1 += 3310.0f * inv_sr; if (p1 >= 1.0f) p1 -= 1.0f;
            p2 += 4870.0f * inv_sr; if (p2 >= 1.0f) p2 -= 1.0f;
            p3 += 6230.0f * inv_sr; if (p3 >= 1.0f) p3 -= 1.0f;
            p4 += 7910.0f * inv_sr; if (p4 >= 1.0f) p4 -= 1.0f;
        }
    } else if (pad == AG_DRUM_CLAP) {
        /* Hand Clap: 3 micro-staggered 10 ms bursts + 140 ms bandpass tail */
        n = 3969u;   /* ~180 ms */
        float x_prev = 0.0f, hp = 0.0f, lp = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float rn = rand_bipolar();
            hp = (rn - x_prev) + 0.62f * hp;
            x_prev = rn;
            lp = 0.52f * hp + 0.48f * lp;

            float env = 0.0f;
            if (t < 0.010f) env = k32_expf(-220.0f * t);
            else if (t < 0.020f) env = 0.92f * k32_expf(-220.0f * (t - 0.010f));
            else if (t < 0.030f) env = 0.95f * k32_expf(-220.0f * (t - 0.020f));
            else env = 0.88f * k32_expf(-20.0f * (t - 0.030f));

            float s = lp * env * vgain * 1.05f;
            if (i + 150u > n) s *= (float)(n - i) * (1.0f / 150.0f);
            g_mix[i] = s;
        }
    } else if (pad == AG_DRUM_TOM_HI || pad == AG_DRUM_TOM_LO) {
        /* High Tom (250 -> 135 Hz, ~220 ms) & Low Tom (145 -> 78 Hz, ~280 ms) */
        int is_hi = (pad == AG_DRUM_TOM_HI);
        n = is_hi ? 4851u : 6174u;
        float f_end = is_hi ? 135.0f : 78.0f;
        float f_span = is_hi ? 115.0f : 67.0f;
        float f_k = is_hi ? 22.0f : 18.0f;
        float a_k = is_hi ? 12.0f : 9.2f;
        float ph = 0.0f, ph2 = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float freq = f_end + f_span * k32_expf(-f_k * t);
            float body = (fast_sin01(ph) + 0.22f * fast_sin01(ph2)) * k32_expf(-a_k * t);
            float stick = (i < 110u) ? (0.35f * rand_bipolar() * k32_expf(-380.0f * t)) : 0.0f;
            float s = (body + stick) * vgain * 0.95f;
            if (i + 200u > n) s *= (float)(n - i) * (1.0f / 200.0f);
            g_mix[i] = s;
            ph += freq * inv_sr; if (ph >= 1.0f) ph -= 1.0f;
            ph2 += (freq * 1.52f) * inv_sr; if (ph2 >= 1.0f) ph2 -= 1.0f;
        }
    } else {
        /* Crash Cymbal: bright metallic shimmer + noise (~550 ms) */
        n = 12127u;
        float p1 = 0.0f, p2 = 0.0f, p3 = 0.0f, p4 = 0.0f, p5 = 0.0f;
        float x_prev = 0.0f, hp1 = 0.0f, hp1_prev = 0.0f, hp2 = 0.0f;
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i * inv_sr;
            float rn = rand_bipolar();
            hp1 = (rn - x_prev) + 0.66f * hp1;
            x_prev = rn;
            hp2 = (hp1 - hp1_prev) + 0.48f * hp2;
            hp1_prev = hp1;

            float shimmer = 0.22f * (fast_sin01(p1) + fast_sin01(p2) + fast_sin01(p3) +
                                     fast_sin01(p4) + fast_sin01(p5));
            float env = k32_expf(-5.2f * t) * vgain * 0.72f;
            if (i < 110u) env *= (float)i * (1.0f / 110.0f);
            if (i + 800u > n) env *= (float)(n - i) * (1.0f / 800.0f);
            g_mix[i] = (0.58f * hp2 + 0.42f * shimmer) * env;

            p1 += 2410.0f * inv_sr; if (p1 >= 1.0f) p1 -= 1.0f;
            p2 += 3570.0f * inv_sr; if (p2 >= 1.0f) p2 -= 1.0f;
            p3 += 4930.0f * inv_sr; if (p3 >= 1.0f) p3 -= 1.0f;
            p4 += 6410.0f * inv_sr; if (p4 >= 1.0f) p4 -= 1.0f;
            p5 += 8290.0f * inv_sr; if (p5 >= 1.0f) p5 -= 1.0f;
        }
    }

    finalize_pcm(n, 0.95f);
    int32_t synth_ms = (int32_t)(k32_time_ms() - t_start);
    int32_t audio_rc = k32_audio_play(g_pcm, n, SYNTH_RATE, 100u);

    const char* dname = ag_drum_name(pad);

    g_hist_seq++;
    g_play_count++;
    g_drums_count++;
    if (source == SRC_PLAYER) g_player_count++;
    else g_coach_count++;

    hist_entry_t entry;
    entry.seq = g_hist_seq;
    entry.strum_seq = dev_seq;
    entry.source = source;
    entry.instrument = INST_DRUMS;
    entry.calibrated = g_calibrated;
    entry.fret = 0u;
    entry.pressed_mask = 0u;
    entry.strings_mask = 0u;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) entry.frets[s] = -1;
    entry.vel = vel;
    entry.meta_a = pad;
    entry.meta_b = 0u;
    entry.stagger_ms = (uint16_t)((n * 1000u) / SYNTH_RATE);
    entry.x_mm = 0;
    entry.latency_ms = synth_ms;
    entry.synth_ms = synth_ms;
    entry.audio_rc = audio_rc;
    entry.samples = n;
    entry.t_atom_ms = t_dev_ms;
    entry.t_mosaico_ms = 0;
    entry.t_synth_ms = t_start;
    scopy(entry.origin, sizeof entry.origin, origin);
    scopy(entry.chord, sizeof entry.chord, dname);
    push_history(&entry);
    if (out_entry) *out_entry = entry;

    g_last_play_seq = dev_seq ? dev_seq : g_hist_seq;
    g_last_play_inst = INST_DRUMS;
    g_last_audio_rc = audio_rc;
    g_last_audio_samples = n;
    g_last_synth_ms = synth_ms;
    g_last_play_rx_ms = t_start;
    scopy(g_last_play_src, sizeof g_last_play_src, origin);
    scopy(g_last_play_notes, sizeof g_last_play_notes, dname);

    str_builder_t lg;
    sb_init(&lg, g_log_buf, sizeof g_log_buf);
    sb_str(&lg, "[synth] t="); sb_i64(&lg, t_start); sb_str(&lg, "ms");
    sb_str(&lg, " ev=drums instrument=drums source="); sb_str(&lg, source == SRC_PLAYER ? "player" : "coach");
    sb_str(&lg, " seq="); sb_u64(&lg, dev_seq ? dev_seq : g_hist_seq);
    sb_str(&lg, " pad="); sb_u64(&lg, pad); sb_ch(&lg, '('); sb_str(&lg, dname); sb_ch(&lg, ')');
    sb_str(&lg, " vel="); sb_u64(&lg, vel);
    sb_str(&lg, " samples="); sb_u64(&lg, n);
    sb_str(&lg, " synth_ms="); sb_i64(&lg, synth_ms);
    sb_str(&lg, " audio_rc="); sb_i64(&lg, audio_rc);
    k32_log(lg.buf, lg.len);

    return audio_rc;
}

static int32_t play_chime(int is_reset, uint32_t* out_samples) {
    uint32_t n = is_reset ? RESET_CHIME_SAMPLES : CHIME_SAMPLES;
    for (uint32_t i = 0u; i < n; i++) g_mix[i] = 0.0f;

    if (!is_reset) {
        ks_add_pluck(440.00f, 0u, n, 1.0f, 0.992f, 0.42f);
        ks_add_pluck(659.25f, 1984u, n, 1.05f, 0.992f, 0.46f);
    } else {
        ks_add_pluck(329.63f, 0u, n, 0.95f, 0.990f, 0.32f);
        ks_add_pluck(220.00f, 1764u, n, 0.95f, 0.990f, 0.28f);
    }

    finalize_pcm(n, 1.05f);
    if (out_samples) *out_samples = n;
    int32_t rc = k32_audio_play(g_pcm, n, SYNTH_RATE, 85u);
    g_last_audio_rc = rc;
    g_last_audio_samples = n;
    return rc;
}

static void flush_pending_strum(void) {
    if (!g_pending_strum) return;
    g_pending_strum = 0u;
    if (seq_already_played(g_pending_msg.seq)) {
        g_dedup_count++;
        return;
    }
    mark_seq_played(g_pending_msg.seq);
    g_fallback_count++;
    uint8_t fb_mask = g_pending_msg.pluck_mask != 0u
                          ? g_pending_msg.pluck_mask
                          : (g_have_state ? g_state_mask : 0u);
    (void)play_guitar_strum(SRC_PLAYER, "strum-fallback",
                            g_pending_msg.seq,
                            g_calibrated,
                            g_have_state ? g_state_fret : 0u,
                            fb_mask,
                            g_have_state ? g_state_x_mm : 0,
                            g_pending_msg.t_atom_ms,
                            g_have_state ? g_state_t_mos_ms : 0);
}

static void enqueue_coach_step(const coach_step_t* step) {
    if (g_coach_q_len >= COACH_QUEUE_CAP) return;
    uint32_t idx = (g_coach_q_head + g_coach_q_len) % COACH_QUEUE_CAP;
    g_coach_q[idx] = *step;
    g_coach_q_len++;
}

static void format_hist_entry_fields(str_builder_t* out, const hist_entry_t* e) {
    sb_str(out, "\"seq\":"); sb_u64(out, e->seq);
    sb_str(out, ",\"strum_seq\":"); sb_u64(out, e->strum_seq);
    sb_str(out, ",\"instrument\":\""); sb_str(out, inst_name(e->instrument));
    sb_str(out, "\",\"source\":\""); sb_str(out, e->source == SRC_PLAYER ? "player" : "coach");
    sb_str(out, "\",\"origin\":\""); sb_str(out, e->origin);
    sb_str(out, "\",\"chord\":\""); sb_str(out, e->chord);
    sb_str(out, "\",\"vel\":"); sb_u64(out, e->vel);
    if (e->instrument == INST_SHAKER) {
        sb_str(out, ",\"accent\":"); sb_u64(out, e->meta_a);
    } else if (e->instrument == INST_KEYS) {
        sb_str(out, ",\"midi\":"); sb_u64(out, e->meta_a);
        sb_str(out, ",\"preset\":\""); sb_str(out, ag_keys_preset_name(e->meta_b)); sb_ch(out, '"');
        sb_str(out, ",\"dur_ms\":"); sb_u64(out, e->stagger_ms);
    } else if (e->instrument == INST_DRUMS) {
        sb_str(out, ",\"pad\":"); sb_u64(out, e->meta_a);
        sb_str(out, ",\"drum\":\""); sb_str(out, ag_drum_name(e->meta_a)); sb_ch(out, '"');
    }
    sb_str(out, ",\"t_atom_ms\":"); sb_i64(out, e->t_atom_ms);
    sb_str(out, ",\"t_mosaico_ms\":"); sb_i64(out, e->t_mosaico_ms);
    sb_str(out, ",\"t_synth_ms\":"); sb_i64(out, e->t_synth_ms);
    sb_str(out, ",\"latency_ms\":"); sb_i64(out, e->latency_ms);
    sb_str(out, ",\"synth_ms\":"); sb_i64(out, e->synth_ms);
    sb_str(out, ",\"calibrated\":"); sb_str(out, e->calibrated ? "true" : "false");
    sb_str(out, ",\"fret\":"); sb_u64(out, e->fret);
    sb_str(out, ",\"frets\":[");
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (s > 0u) sb_ch(out, ',');
        sb_i64(out, e->frets[s]);
    }
    sb_str(out, "],\"pressed_mask\":"); sb_u64(out, e->pressed_mask);
    sb_str(out, ",\"strings_mask\":"); sb_u64(out, e->strings_mask);

    sb_str(out, ",\"strings\":[");
    int first = 1;
    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
        if (e->frets[s] < 0) continue;
        if (!first) sb_ch(out, ',');
        first = 0;
        sb_ch(out, '"'); sb_str(out, ag_string_name(s)); sb_ch(out, '"');
    }

    sb_str(out, "],\"notes\":[");
    if (e->instrument == INST_KEYS) {
        sb_ch(out, '"'); sb_str(out, e->chord); sb_ch(out, '"');
    } else if (e->instrument == INST_GUITAR) {
        first = 1;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (e->frets[s] < 0) continue;
            if (!first) sb_ch(out, ',');
            first = 0;
            char note[5];
            (void)ag_note_name(s, (uint32_t)e->frets[s], note);
            sb_ch(out, '"'); sb_str(out, note); sb_ch(out, '"');
        }
    }

    sb_str(out, "],\"freqs_hz\":[");
    if (e->instrument == INST_KEYS) {
        sb_freq1(out, ag_midi_freq_hz(e->meta_a));
    } else if (e->instrument == INST_GUITAR) {
        first = 1;
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
            if (e->frets[s] < 0) continue;
            if (!first) sb_ch(out, ',');
            first = 0;
            sb_freq1(out, ag_string_freq_hz(s, (uint32_t)e->frets[s]));
        }
    }

    sb_str(out, "],\"x_mm\":"); sb_i64(out, e->x_mm);
    sb_str(out, ",\"stagger_ms\":"); sb_u64(out, e->stagger_ms);
    sb_str(out, ",\"audio_rc\":"); sb_i64(out, e->audio_rc);
    sb_str(out, ",\"samples\":"); sb_u64(out, e->samples);
}

static void format_hist_entry_json(str_builder_t* out, const hist_entry_t* e) {
    sb_ch(out, '{');
    format_hist_entry_fields(out, e);
    sb_ch(out, '}');
}

/* ---- Kube32 Wasm Pod Exports ----------------------------------------- */

K32_EXPORT("k32_init") int32_t k32_init(void) {
    uint32_t seed = k32_random();
    if (seed != 0u) g_prng_state ^= seed;

    int64_t now = k32_time_ms();
    str_builder_t lg;
    sb_init(&lg, g_log_buf, sizeof g_log_buf);
    sb_str(&lg, "[synth] t="); sb_i64(&lg, now); sb_str(&lg, "ms");
    sb_str(&lg, " ev=init rate="); sb_u64(&lg, SYNTH_RATE);
    sb_str(&lg, " instruments=guitar,shaker,keys,drums hist_cap="); sb_u64(&lg, HIST_CAP);
    sb_str(&lg, " topics=control,state,strum,play,shaker,keys,drums");
    k32_log(lg.buf, lg.len);
    return 0;
}

K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof g_req_buf ? (uint32_t)(uintptr_t)g_req_buf : 0u;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now = k32_time_ms();
    int work_left = 0;

    if (g_pending_strum) {
        if (now - g_pending_rx_ms >= FALLBACK_DELAY_MS) {
            flush_pending_strum();
        } else {
            work_left = 1;
        }
    }

    if (g_coach_q_len > 0u) {
        coach_step_t* head = &g_coach_q[g_coach_q_head];
        if (now >= head->due_ms) {
            coach_step_t step = *head;
            g_coach_q_head = (g_coach_q_head + 1u) % COACH_QUEUE_CAP;
            g_coach_q_len--;
            uint8_t mask = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                if (step.frets[s] >= 0) mask |= (uint8_t)(1u << s);
            }
            (void)play_frets_chord(SRC_COACH, "coach-seq", step.chord, 0u,
                                   g_calibrated, step.base_fret, mask, step.frets,
                                   0, step.stagger_ms, step.volume_pct, now, now, 0);
        }
        if (g_coach_q_len > 0u) work_left = 1;
    }

    return work_left;
}

K32_EXPORT("k32_event") int32_t k32_event(uint32_t topic_ptr, uint32_t topic_len,
                                          uint32_t data_ptr, uint32_t data_len) {
    const char* topic = (const char*)(uintptr_t)topic_ptr;
    const char* data  = (const char*)(uintptr_t)data_ptr;
    int64_t now = k32_time_ms();

    /* 1. airguitar.control */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_CONTROL)) {
        ag_control_msg_t msg;
        if (!ag_decode_control(data, data_len, &msg)) return 0;
        g_control_count++;
        int is_reset = (msg.action == AG_CTRL_RESET);
        if (msg.action == AG_CTRL_CALIBRATE || msg.action == AG_CTRL_RECALIBRATE) {
            g_calibrated = 1u;
            g_state_fret = 0u;
            g_state_x_mm = 0;
        } else if (is_reset) {
            g_calibrated = 0u;
        }

        uint32_t chime_samples = 0u;
        int32_t rc = play_chime(is_reset, &chime_samples);

        str_builder_t lg;
        sb_init(&lg, g_log_buf, sizeof g_log_buf);
        sb_str(&lg, "[synth] t="); sb_i64(&lg, now); sb_str(&lg, "ms");
        sb_str(&lg, " ev=control act="); sb_str(&lg, ag_ctrl_action_name(msg.action));
        sb_ch(&lg, '('); sb_u64(&lg, msg.action); sb_ch(&lg, ')');
        sb_str(&lg, " seq="); sb_u64(&lg, msg.seq);
        sb_str(&lg, " t_atom="); sb_i64(&lg, msg.t_atom_ms); sb_str(&lg, "ms");
        sb_str(&lg, " press="); sb_u64(&lg, msg.press_ms); sb_str(&lg, "ms");
        sb_str(&lg, " cal="); sb_u64(&lg, g_calibrated);
        sb_str(&lg, " audio_rc="); sb_i64(&lg, rc);
        sb_str(&lg, " samples="); sb_u64(&lg, chime_samples);
        k32_log(lg.buf, lg.len);
        return 0;
    }

    /* 2. airguitar.state */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_STATE)) {
        ag_state_msg_t st;
        if (!ag_decode_state(data, data_len, &st)) return 0;
        g_state_count++;
        int changed = (!g_have_state) ||
                      (st.calibrated != g_calibrated) ||
                      (st.fret != g_state_fret) ||
                      (st.strings_mask != g_state_mask);
        g_have_state = 1u;
        g_state_seq = st.seq;
        g_calibrated = st.calibrated;
        g_state_fret = st.fret;
        g_state_mask = st.strings_mask;
        g_state_x_mm = st.x_mm;
        g_state_t_mos_ms = st.t_mosaico_ms;
        g_state_rx_ms = now;

        if (changed || (now - g_last_state_log_ms >= 500)) {
            g_last_state_log_ms = now;
            char s_names[32];
            (void)ag_format_strings_mask(st.strings_mask, s_names, sizeof s_names);
            str_builder_t lg;
            sb_init(&lg, g_log_buf, sizeof g_log_buf);
            sb_str(&lg, "[synth] t="); sb_i64(&lg, now); sb_str(&lg, "ms");
            sb_str(&lg, " ev=state seq="); sb_u64(&lg, st.seq);
            sb_str(&lg, " cal="); sb_u64(&lg, st.calibrated);
            sb_str(&lg, " fret="); sb_u64(&lg, st.fret);
            sb_str(&lg, " mask="); sb_u64(&lg, st.strings_mask);
            sb_ch(&lg, '('); sb_str(&lg, s_names); sb_ch(&lg, ')');
            sb_str(&lg, " x_mm="); sb_i64(&lg, st.x_mm);
            sb_str(&lg, " t_mos="); sb_i64(&lg, st.t_mosaico_ms); sb_str(&lg, "ms");
            k32_log(lg.buf, lg.len);
        }
        return 0;
    }

    /* 3. airguitar.play (latched guitar strum from ESP-Mosaico) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_PLAY)) {
        ag_play_msg_t p;
        if (!ag_decode_play(data, data_len, &p)) return 0;

        if (g_pending_strum && g_pending_msg.seq == p.seq) {
            g_pending_strum = 0u;
        }
        if (seq_already_played(p.seq)) {
            g_dedup_count++;
            str_builder_t lg;
            sb_init(&lg, g_log_buf, sizeof g_log_buf);
            sb_str(&lg, "[synth] t="); sb_i64(&lg, now); sb_str(&lg, "ms");
            sb_str(&lg, " ev=play_dup seq="); sb_u64(&lg, p.seq);
            sb_str(&lg, " skipped=1");
            k32_log(lg.buf, lg.len);
            return 0;
        }

        mark_seq_played(p.seq);
        g_have_state = 1u;
        g_calibrated = p.calibrated;
        g_state_fret = p.fret;
        g_state_mask = p.strings_mask;
        g_state_x_mm = p.x_mm;
        g_state_t_mos_ms = p.t_mosaico_ms;

        if (p.has_frets) {
            uint8_t raw_mask = (uint8_t)(p.strings_mask & AG_ALL_STRINGS_MASK);
            uint8_t play_mask = raw_mask != 0u ? raw_mask : AG_ALL_STRINGS_MASK;
            int8_t frets[AG_NUM_STRINGS];
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                if ((play_mask & (1u << s)) != 0u && p.frets[s] >= 0) {
                    int8_t f = p.frets[s] > (int8_t)AG_MAX_FRET ? (int8_t)AG_MAX_FRET : p.frets[s];
                    frets[s] = f;
                } else {
                    frets[s] = -1;
                }
            }
            (void)play_frets_chord(SRC_PLAYER, "mosaico-play", "", p.seq, p.calibrated,
                                   p.fret > AG_MAX_FRET ? AG_MAX_FRET : p.fret,
                                   raw_mask, frets, p.x_mm, DEFAULT_STAGGER_MS, 100u,
                                   p.t_atom_ms, p.t_mosaico_ms, 0);
        } else {
            (void)play_guitar_strum(SRC_PLAYER, "mosaico-play", p.seq, p.calibrated,
                                    p.fret, p.strings_mask, p.x_mm, p.t_atom_ms, p.t_mosaico_ms);
        }
        return 0;
    }

    /* 4. airguitar.strum (direct guitar strum trigger) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_STRUM)) {
        ag_strum_msg_t s;
        if (!ag_decode_strum(data, data_len, &s)) return 0;
        g_strum_count++;
        g_last_strum_seq = s.seq;
        g_last_strum_rx_ms = now;

        str_builder_t lg;
        sb_init(&lg, g_log_buf, sizeof g_log_buf);
        sb_str(&lg, "[synth] t="); sb_i64(&lg, now); sb_str(&lg, "ms");
        sb_str(&lg, " ev=strum_rx seq="); sb_u64(&lg, s.seq);
        sb_str(&lg, " t_atom="); sb_i64(&lg, s.t_atom_ms); sb_str(&lg, "ms");
        sb_str(&lg, " press="); sb_u64(&lg, s.press_ms); sb_str(&lg, "ms");
        k32_log(lg.buf, lg.len);

        if (seq_already_played(s.seq)) {
            g_dedup_count++;
            return 0;
        }
        if (g_pending_strum && g_pending_msg.seq != s.seq) {
            flush_pending_strum();
        }
        g_pending_strum = 1u;
        g_pending_msg = s;
        g_pending_rx_ms = now;
        return 0;
    }

    /* 5. airguitar.shaker (Atom egg-shaker) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_SHAKER)) {
        ag_shaker_msg_t sh;
        if (!ag_decode_shaker(data, data_len, &sh)) return 0;
        (void)play_shaker(SRC_PLAYER, "shaker", sh.seq, sh.vel, sh.accent, sh.t_dev_ms, 0);
        return 0;
    }

    /* 6. airguitar.keys (Cardputer chromatic keys) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_KEYS)) {
        ag_keys_msg_t ky;
        if (!ag_decode_keys(data, data_len, &ky)) return 0;
        (void)play_keys(SRC_PLAYER, "keys", ky.seq, ky.midi, ky.vel, ky.preset, ky.dur_ms, ky.t_dev_ms, 0);
        return 0;
    }

    /* 7. airguitar.drums (Cardputer Adv 8-pad drums) */
    if (ag_topic_eq(topic, topic_len, AG_TOPIC_DRUMS)) {
        ag_drums_msg_t dr;
        if (!ag_decode_drums(data, data_len, &dr)) return 0;
        (void)play_drum(SRC_PLAYER, "drums", dr.seq, dr.pad, dr.vel, dr.t_dev_ms, 0);
        return 0;
    }

    return 0;
}

/* ---- HTTP Handler ---------------------------------------------------- */

static const char* find_http_body(const char* r, const char* end, uint32_t* out_len) {
    for (const char* p = r; p + 1 < end; p++) {
        if (p[0] == '\n' && p[1] == '\n') {
            *out_len = (uint32_t)(end - (p + 2));
            return p + 2;
        }
        if (p + 3 < end && p[0] == '\r' && p[1] == '\n' && p[2] == '\r' && p[3] == '\n') {
            *out_len = (uint32_t)(end - (p + 4));
            return p + 4;
        }
    }
    *out_len = 0u;
    return end;
}

static int32_t send_entry_resp(int32_t rc, const hist_entry_t* entry) {
    str_builder_t out;
    sb_init(&out, g_out_buf, sizeof g_out_buf);
    sb_str(&out, "{\"ok\":"); sb_str(&out, rc >= 0 ? "true" : "false");
    sb_ch(&out, ',');
    format_hist_entry_fields(&out, entry);
    sb_str(&out, "}\n");
    int32_t status = rc >= 0 ? 200 : 503;
    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(out.buf, out.len);
    k32_resp_end();
    return status;
}

K32_EXPORT("k32_handle") int32_t k32_handle(uint32_t ptr, uint32_t len) {
    const char* r = (const char*)(uintptr_t)ptr;
    const char* end = r + len;

    const char* sp1 = r;
    while (sp1 < end && *sp1 != ' ') sp1++;
    const char* uri = sp1 < end ? sp1 + 1 : end;
    const char* uri_end = uri;
    while (uri_end < end && *uri_end != ' ' && *uri_end != '\n' && *uri_end != '\r') uri_end++;
    const char* qmark = uri;
    while (qmark < uri_end && *qmark != '?') qmark++;
    uint32_t path_len = (uint32_t)(qmark - uri);

    uint32_t body_len = 0u;
    const char* body = find_http_body(r, end, &body_len);

    /* GET /history?limit=20&since_seq=0&source=player|coach|all&instrument=all|guitar|shaker|keys|drums */
    if (path_eq(uri, path_len, "/history")) {
        uint32_t limit = 20u;
        uint32_t since_seq = 0u;
        int want_source = -1;
        int want_inst = -1;

        if (qmark < uri_end) {
            (void)parse_query_u32(qmark, uri_end, "limit", &limit);
            (void)parse_query_u32(qmark, uri_end, "since_seq", &since_seq);
            const char* sv = 0;
            uint32_t sl = 0u;
            if (parse_query_str(qmark, uri_end, "source", &sv, &sl)) {
                if (str_eq_ci(sv, sl, "player")) want_source = (int)SRC_PLAYER;
                else if (str_eq_ci(sv, sl, "coach")) want_source = (int)SRC_COACH;
            }
            if (parse_query_str(qmark, uri_end, "instrument", &sv, &sl)) {
                if (str_eq_ci(sv, sl, "guitar")) want_inst = (int)INST_GUITAR;
                else if (str_eq_ci(sv, sl, "shaker")) want_inst = (int)INST_SHAKER;
                else if (str_eq_ci(sv, sl, "keys")) want_inst = (int)INST_KEYS;
                else if (str_eq_ci(sv, sl, "drums")) want_inst = (int)INST_DRUMS;
            }
        }
        if (limit == 0u || limit > HIST_CAP) limit = HIST_CAP;

        uint32_t matched[HIST_CAP];
        uint32_t mcount = 0u;
        uint32_t oldest = (g_hist_count == HIST_CAP) ? g_hist_write : 0u;
        for (uint32_t i = 0u; i < g_hist_count; i++) {
            uint32_t idx = (oldest + i) % HIST_CAP;
            const hist_entry_t* e = &g_hist[idx];
            if (e->seq <= since_seq) continue;
            if (want_source >= 0 && (int)e->source != want_source) continue;
            if (want_inst >= 0 && (int)e->instrument != want_inst) continue;
            matched[mcount++] = idx;
        }
        uint32_t start_m = mcount > limit ? (mcount - limit) : 0u;

        const char* src_filter_str = want_source == (int)SRC_PLAYER ? "player"
                                     : (want_source == (int)SRC_COACH ? "coach" : "all");

        k32_resp_begin(200, "application/json", 16u);
        str_builder_t out;
        sb_init(&out, g_out_buf, sizeof g_out_buf);
        sb_str(&out, "{\"ok\":true,\"pod\":\"airguitar-synth\",\"source_filter\":\"");
        sb_str(&out, src_filter_str);
        sb_str(&out, "\",\"instrument_filter\":\"");
        sb_str(&out, want_inst < 0 ? "all" : inst_name((uint8_t)want_inst));
        sb_str(&out, "\",\"uptime_ms\":"); sb_i64(&out, k32_time_ms());
        sb_str(&out, ",\"total_events\":"); sb_u64(&out, g_hist_seq);
        sb_str(&out, ",\"latest_seq\":"); sb_u64(&out, g_hist_seq);
        sb_str(&out, ",\"count\":"); sb_u64(&out, mcount - start_m);
        sb_str(&out, ",\"live_state\":{\"calibrated\":"); sb_str(&out, g_calibrated ? "true" : "false");
        sb_str(&out, ",\"have_state\":"); sb_str(&out, g_have_state ? "true" : "false");
        sb_str(&out, ",\"fret\":"); sb_u64(&out, g_state_fret);
        sb_str(&out, ",\"strings_mask\":"); sb_u64(&out, g_state_mask);
        sb_str(&out, ",\"strings\":[");
        {
            int first_s = 1;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                if ((g_state_mask & (1u << s)) == 0u) continue;
                if (!first_s) sb_ch(&out, ',');
                first_s = 0;
                sb_ch(&out, '"'); sb_str(&out, ag_string_name(s)); sb_ch(&out, '"');
            }
        }
        sb_str(&out, "],\"x_mm\":"); sb_i64(&out, g_state_x_mm);
        sb_str(&out, ",\"t_mosaico_ms\":"); sb_i64(&out, g_state_t_mos_ms);
        sb_str(&out, "},\"events\":[");
        k32_resp_write(out.buf, out.len);

        for (uint32_t i = start_m; i < mcount; i++) {
            sb_init(&out, g_out_buf, sizeof g_out_buf);
            if (i > start_m) sb_ch(&out, ',');
            format_hist_entry_json(&out, &g_hist[matched[i]]);
            k32_resp_write(out.buf, out.len);
        }
        k32_resp_write("]}\n", 3u);
        k32_resp_end();
        return 200;
    }

    /* POST/GET /play or /inject (Coach / verifier sound injection across all 4 instruments) */
    if (path_eq(uri, path_len, "/play") || path_eq(uri, path_len, "/inject")) {
        /* Detect instrument: explicit ?instrument= / {"instrument":...}, or implicit midi/pad/accent */
        int target_inst = -1;
        const char* iv = 0;
        uint32_t il = 0u;
        if ((qmark < uri_end && parse_query_str(qmark, uri_end, "instrument", &iv, &il)) ||
            (body_len > 0u && json_get_str(body, body_len, "instrument", &iv, &il))) {
            if (str_eq_ci(iv, il, "shaker")) target_inst = (int)INST_SHAKER;
            else if (str_eq_ci(iv, il, "keys")) target_inst = (int)INST_KEYS;
            else if (str_eq_ci(iv, il, "drums") || str_eq_ci(iv, il, "drum")) target_inst = (int)INST_DRUMS;
            else if (str_eq_ci(iv, il, "guitar")) target_inst = (int)INST_GUITAR;
        }

        uint32_t tmp_u = 0u;
        const char* tmp_s = 0;
        uint32_t tmp_l = 0u;
        int has_pad = (qmark < uri_end && parse_query_str(qmark, uri_end, "pad", &tmp_s, &tmp_l)) ||
                      (body_len > 0u && (ag_json_get_u32(body, body_len, "pad", &tmp_u) ||
                                         json_get_str(body, body_len, "pad", &tmp_s, &tmp_l)));
        int has_midi = (qmark < uri_end && parse_query_u32(qmark, uri_end, "midi", &tmp_u)) ||
                       (body_len > 0u && ag_json_get_u32(body, body_len, "midi", &tmp_u));
        int has_accent = (qmark < uri_end && parse_query_u32(qmark, uri_end, "accent", &tmp_u)) ||
                         (body_len > 0u && ag_json_get_u32(body, body_len, "accent", &tmp_u));

        if (target_inst < 0) {
            if (has_pad) target_inst = (int)INST_DRUMS;
            else if (has_midi) target_inst = (int)INST_KEYS;
            else if (has_accent) target_inst = (int)INST_SHAKER;
            else target_inst = (int)INST_GUITAR;
        }

        uint32_t vel = 90u;
        if (qmark < uri_end) {
            if (!parse_query_u32(qmark, uri_end, "vel", &vel)) {
                (void)parse_query_u32(qmark, uri_end, "volume", &vel);
            }
        }
        if (body_len > 0u) {
            if (ag_json_get_u32(body, body_len, "vel", &tmp_u)) vel = tmp_u;
            else if (ag_json_get_u32(body, body_len, "volume", &tmp_u)) vel = tmp_u;
        }

        /* ---- Shaker injection ---- */
        if (target_inst == (int)INST_SHAKER) {
            uint32_t accent = 1u;
            if (qmark < uri_end) (void)parse_query_u32(qmark, uri_end, "accent", &accent);
            if (body_len > 0u && ag_json_get_u32(body, body_len, "accent", &tmp_u)) accent = tmp_u;
            hist_entry_t entry;
            int32_t rc = play_shaker(SRC_COACH, "coach-shaker", 0u, (uint8_t)vel, (uint8_t)accent, k32_time_ms(), &entry);
            return send_entry_resp(rc, &entry);
        }

        /* ---- Keys injection ---- */
        if (target_inst == (int)INST_KEYS) {
            uint32_t midi = 60u;
            uint32_t preset = AG_KEYS_PRESET_EPIANO;
            uint32_t dur = AG_KEYS_DEFAULT_DUR;
            if (qmark < uri_end) {
                (void)parse_query_u32(qmark, uri_end, "midi", &midi);
                if (!parse_query_u32(qmark, uri_end, "dur", &dur)) {
                    (void)parse_query_u32(qmark, uri_end, "dur_ms", &dur);
                }
                if (parse_query_str(qmark, uri_end, "preset", &tmp_s, &tmp_l)) {
                    (void)parse_keys_preset_str(tmp_s, tmp_l, &preset);
                }
            }
            if (body_len > 0u) {
                if (ag_json_get_u32(body, body_len, "midi", &tmp_u)) midi = tmp_u;
                if (ag_json_get_u32(body, body_len, "dur", &tmp_u)) dur = tmp_u;
                if (ag_json_get_u32(body, body_len, "dur_ms", &tmp_u)) dur = tmp_u;
                if (ag_json_get_u32(body, body_len, "preset", &tmp_u)) preset = tmp_u;
                else if (json_get_str(body, body_len, "preset", &tmp_s, &tmp_l)) {
                    (void)parse_keys_preset_str(tmp_s, tmp_l, &preset);
                }
            }
            hist_entry_t entry;
            int32_t rc = play_keys(SRC_COACH, "coach-keys", 0u, (uint8_t)midi, (uint8_t)vel,
                                   (uint8_t)preset, (uint16_t)dur, k32_time_ms(), &entry);
            return send_entry_resp(rc, &entry);
        }

        /* ---- Drums injection ---- */
        if (target_inst == (int)INST_DRUMS) {
            uint32_t pad = AG_DRUM_KICK;
            if (qmark < uri_end && parse_query_str(qmark, uri_end, "pad", &tmp_s, &tmp_l)) {
                (void)parse_drum_pad_str(tmp_s, tmp_l, &pad);
            }
            if (body_len > 0u) {
                if (ag_json_get_u32(body, body_len, "pad", &tmp_u)) pad = tmp_u;
                else if (json_get_str(body, body_len, "pad", &tmp_s, &tmp_l)) {
                    (void)parse_drum_pad_str(tmp_s, tmp_l, &pad);
                }
            }
            hist_entry_t entry;
            int32_t rc = play_drum(SRC_COACH, "coach-drums", 0u, (uint8_t)pad, (uint8_t)vel, k32_time_ms(), &entry);
            return send_entry_resp(rc, &entry);
        }

        /* ---- Guitar injection (100% backward-compatible MCP coach contract) ---- */
        uint32_t stagger_ms = DEFAULT_STAGGER_MS;
        uint32_t volume_pct = 100u;
        uint32_t step_ms = 420u;

        if (qmark < uri_end) {
            (void)parse_query_u32(qmark, uri_end, "stagger_ms", &stagger_ms);
            if (!parse_query_u32(qmark, uri_end, "volume", &volume_pct)) {
                (void)parse_query_u32(qmark, uri_end, "volume_pct", &volume_pct);
            }
            (void)parse_query_u32(qmark, uri_end, "step_ms", &step_ms);
        }
        if (body_len > 0u) {
            if (ag_json_get_u32(body, body_len, "stagger_ms", &tmp_u)) stagger_ms = tmp_u;
            if (ag_json_get_u32(body, body_len, "volume", &tmp_u)) volume_pct = tmp_u;
            if (ag_json_get_u32(body, body_len, "volume_pct", &tmp_u)) volume_pct = tmp_u;
            if (ag_json_get_u32(body, body_len, "step_ms", &tmp_u)) step_ms = tmp_u;
        }
        if (stagger_ms > MAX_STAGGER_MS) stagger_ms = MAX_STAGGER_MS;
        if (volume_pct == 0u || volume_pct > 100u) volume_pct = 100u;
        if (step_ms < 120u) step_ms = 120u;
        if (step_ms > 1500u) step_ms = 1500u;

        const char* seq_ptr = 0;
        uint32_t seq_len = 0u;
        int has_seq = 0;
        if (qmark < uri_end && parse_query_str(qmark, uri_end, "sequence", &seq_ptr, &seq_len)) {
            has_seq = 1;
        } else if (body_len > 0u &&
                   (json_get_array_slice(body, body_len, "sequence", &seq_ptr, &seq_len) ||
                    json_get_str(body, body_len, "sequence", &seq_ptr, &seq_len) ||
                    json_get_array_slice(body, body_len, "notes", &seq_ptr, &seq_len))) {
            has_seq = 1;
        }

        if (has_seq && seq_len > 0u) {
            g_coach_q_head = 0u;
            g_coach_q_len = 0u;
            int64_t now = k32_time_ms();
            uint32_t steps_parsed = 0u;
            int32_t first_rc = 0;
            hist_entry_t first_entry;
            int have_first = 0;

            uint32_t p = 0u;
            while (p < seq_len && steps_parsed < COACH_QUEUE_CAP + 1u) {
                uint32_t seg_start = p;
                while (p < seq_len && seq_ptr[p] != ',') p++;
                uint32_t seg_len = p - seg_start;
                if (p < seq_len && seq_ptr[p] == ',') p++;

                int8_t f[AG_NUM_STRINGS];
                char lbl[12] = "";
                if (!resolve_chord_or_note(seq_ptr + seg_start, seg_len, f, lbl)) continue;

                if (steps_parsed == 0u) {
                    uint8_t mask = 0u;
                    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                        if (f[s] >= 0) mask |= (uint8_t)(1u << s);
                    }
                    first_rc = play_frets_chord(SRC_COACH, "coach-seq", lbl, 0u,
                                                g_calibrated, 0u, mask, f,
                                                0, (uint16_t)stagger_ms, (uint8_t)volume_pct,
                                                now, now, &first_entry);
                    have_first = 1;
                } else {
                    coach_step_t st;
                    for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) st.frets[s] = f[s];
                    st.base_fret = 0u;
                    st.stagger_ms = (uint16_t)stagger_ms;
                    st.volume_pct = (uint8_t)volume_pct;
                    st.due_ms = now + (int64_t)(steps_parsed * step_ms);
                    scopy(st.chord, sizeof st.chord, lbl);
                    enqueue_coach_step(&st);
                }
                steps_parsed++;
            }

            if (!have_first) {
                k32_resp_begin(400, "application/json", 16u);
                k32_resp_write("{\"ok\":false,\"error\":\"invalid_sequence\"}\n", 40u);
                k32_resp_end();
                return 400;
            }

            str_builder_t out;
            sb_init(&out, g_out_buf, sizeof g_out_buf);
            sb_str(&out, "{\"ok\":"); sb_str(&out, first_rc >= 0 ? "true" : "false");
            sb_str(&out, ",\"mode\":\"sequence\",\"steps\":"); sb_u64(&out, steps_parsed);
            sb_str(&out, ",\"queued\":"); sb_u64(&out, g_coach_q_len);
            sb_str(&out, ",\"step_ms\":"); sb_u64(&out, step_ms);
            sb_str(&out, ",\"first\":");
            format_hist_entry_json(&out, &first_entry);
            sb_str(&out, "}\n");
            int32_t status = first_rc >= 0 ? 200 : 503;
            k32_resp_begin(status, "application/json", 16u);
            k32_resp_write(out.buf, out.len);
            k32_resp_end();
            return status;
        }

        int8_t frets[AG_NUM_STRINGS];
        for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) frets[s] = -1;
        char chord_lbl[12] = "";
        uint8_t base_fret = 0u;
        uint8_t pressed_mask = AG_ALL_STRINGS_MASK;
        int resolved = 0;

        const char* cv = 0;
        uint32_t cl = 0u;
        if ((qmark < uri_end && (parse_query_str(qmark, uri_end, "chord", &cv, &cl) ||
                                 parse_query_str(qmark, uri_end, "note", &cv, &cl))) ||
            (body_len > 0u && (json_get_str(body, body_len, "chord", &cv, &cl) ||
                               json_get_str(body, body_len, "note", &cv, &cl)))) {
            if (!resolve_chord_or_note(cv, cl, frets, chord_lbl)) {
                k32_resp_begin(400, "application/json", 16u);
                k32_resp_write("{\"ok\":false,\"error\":\"unknown_chord\"}\n", 37u);
                k32_resp_end();
                return 400;
            }
            pressed_mask = 0u;
            for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                if (frets[s] >= 0) pressed_mask |= (uint8_t)(1u << s);
            }
            resolved = 1;
        }

        if (!resolved) {
            const char* fv = 0;
            uint32_t fl = 0u;
            if ((qmark < uri_end && parse_query_str(qmark, uri_end, "frets", &fv, &fl)) ||
                (body_len > 0u && (json_get_array_slice(body, body_len, "frets", &fv, &fl) ||
                                   json_get_str(body, body_len, "frets", &fv, &fl)))) {
                if (!parse_frets_csv(fv, fl, frets)) {
                    k32_resp_begin(400, "application/json", 16u);
                    k32_resp_write("{\"ok\":false,\"error\":\"invalid_frets\"}\n", 37u);
                    k32_resp_end();
                    return 400;
                }
                pressed_mask = 0u;
                for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                    if (frets[s] >= 0) pressed_mask |= (uint8_t)(1u << s);
                }
                resolved = 1;
            }
        }

        if (!resolved) {
            uint32_t fret = 0u;
            uint32_t strings = AG_ALL_STRINGS_MASK;
            uint32_t single_str = 99u;
            int has_single = 0;
            if (qmark < uri_end) {
                (void)parse_query_u32(qmark, uri_end, "fret", &fret);
                if (!parse_query_u32(qmark, uri_end, "strings", &strings) &&
                    !parse_query_u32(qmark, uri_end, "strings_mask", &strings)) {
                    (void)parse_query_u32(qmark, uri_end, "mask", &strings);
                }
                if (parse_query_u32(qmark, uri_end, "string", &single_str)) has_single = 1;
            }
            if (body_len > 0u) {
                if (ag_json_get_u32(body, body_len, "fret", &tmp_u)) fret = tmp_u;
                if (ag_json_get_u32(body, body_len, "strings", &tmp_u)) strings = tmp_u;
                if (ag_json_get_u32(body, body_len, "strings_mask", &tmp_u)) strings = tmp_u;
                if (ag_json_get_u32(body, body_len, "mask", &tmp_u)) strings = tmp_u;
                if (ag_json_get_u32(body, body_len, "string", &tmp_u)) { single_str = tmp_u; has_single = 1; }
            }
            if (fret > AG_MAX_FRET) fret = AG_MAX_FRET;
            base_fret = (uint8_t)fret;
            if (has_single && single_str < AG_NUM_STRINGS) {
                frets[single_str] = (int8_t)fret;
                pressed_mask = (uint8_t)(1u << single_str);
            } else {
                strings &= AG_ALL_STRINGS_MASK;
                pressed_mask = (uint8_t)strings;
                uint8_t eff = strings != 0u ? (uint8_t)strings : AG_ALL_STRINGS_MASK;
                for (uint32_t s = 0u; s < AG_NUM_STRINGS; s++) {
                    frets[s] = (eff & (1u << s)) ? (int8_t)fret : -1;
                }
            }
        }

        int64_t now = k32_time_ms();
        hist_entry_t entry;
        int32_t rc = play_frets_chord(SRC_COACH, "coach", chord_lbl, 0u,
                                      g_calibrated, base_fret, pressed_mask, frets,
                                      0, (uint16_t)stagger_ms, (uint8_t)volume_pct,
                                      now, now, &entry);
        return send_entry_resp(rc, &entry);
    }

    /* POST/GET /test-strum?fret=0&strings=63 */
    if (path_eq(uri, path_len, "/test-strum")) {
        uint32_t fret = g_have_state ? g_state_fret : 0u;
        uint32_t strings = g_have_state ? g_state_mask : AG_ALL_STRINGS_MASK;
        uint8_t src_kind = SRC_COACH;
        if (qmark < uri_end) {
            (void)parse_query_u32(qmark, uri_end, "fret", &fret);
            if (!parse_query_u32(qmark, uri_end, "strings", &strings)) {
                (void)parse_query_u32(qmark, uri_end, "mask", &strings);
            }
            const char* sv = 0;
            uint32_t sl = 0u;
            if (parse_query_str(qmark, uri_end, "source", &sv, &sl) && str_eq_ci(sv, sl, "player")) {
                src_kind = SRC_PLAYER;
            }
        }
        if (fret > AG_MAX_FRET) fret = AG_MAX_FRET;
        strings &= AG_ALL_STRINGS_MASK;

        g_test_strum_count++;
        int64_t now = k32_time_ms();
        int32_t rc = play_guitar_strum(src_kind, "http-test", g_test_strum_count, g_calibrated,
                                       (uint8_t)fret, (uint8_t)strings, g_state_x_mm, now, now);

        uint8_t play_mask = strings != 0u ? (uint8_t)strings : AG_ALL_STRINGS_MASK;
        const char* mode = strings != 0u ? "pressed" : "all-open";

        str_builder_t out;
        sb_init(&out, g_out_buf, sizeof g_out_buf);
        sb_str(&out, "{\"ok\":"); sb_str(&out, rc >= 0 ? "true" : "false");
        sb_str(&out, ",\"instrument\":\"guitar\",\"fret\":"); sb_u64(&out, fret);
        sb_str(&out, ",\"pressed_mask\":"); sb_u64(&out, strings);
        sb_str(&out, ",\"play_mask\":"); sb_u64(&out, play_mask);
        sb_str(&out, ",\"mode\":\""); sb_str(&out, mode);
        sb_str(&out, "\",\"notes\":\""); sb_str(&out, g_last_play_notes);
        sb_str(&out, "\",\"audio_rc\":"); sb_i64(&out, rc);
        sb_str(&out, ",\"samples\":"); sb_u64(&out, SYNTH_SAMPLES);
        sb_str(&out, ",\"synth_ms\":"); sb_i64(&out, g_last_synth_ms);
        sb_str(&out, "}\n");

        int32_t status = rc >= 0 ? 200 : 503;
        k32_resp_begin(status, "application/json", 16u);
        k32_resp_write(out.buf, out.len);
        k32_resp_end();
        return status;
    }

    /* POST/GET /test-chime */
    if (path_eq(uri, path_len, "/test-chime")) {
        uint32_t samples = 0u;
        int32_t rc = play_chime(0, &samples);
        str_builder_t out;
        sb_init(&out, g_out_buf, sizeof g_out_buf);
        sb_str(&out, "{\"ok\":"); sb_str(&out, rc >= 0 ? "true" : "false");
        sb_str(&out, ",\"audio_rc\":"); sb_i64(&out, rc);
        sb_str(&out, ",\"samples\":"); sb_u64(&out, samples);
        sb_str(&out, "}\n");
        int32_t status = rc >= 0 ? 200 : 503;
        k32_resp_begin(status, "application/json", 16u);
        k32_resp_write(out.buf, out.len);
        k32_resp_end();
        return status;
    }

    /* GET /status or GET / */
    if (path_eq(uri, path_len, "/status") || path_eq(uri, path_len, "/")) {
        char state_names[32];
        (void)ag_format_strings_mask(g_state_mask, state_names, sizeof state_names);

        str_builder_t out;
        sb_init(&out, g_out_buf, sizeof g_out_buf);
        sb_str(&out, "{\"ok\":true,\"pod\":\"airguitar-synth\"");
        sb_str(&out, ",\"instruments\":[\"guitar\",\"shaker\",\"keys\",\"drums\"]");
        sb_str(&out, ",\"uptime_ms\":"); sb_i64(&out, k32_time_ms());
        sb_str(&out, ",\"calibrated\":"); sb_str(&out, g_calibrated ? "true" : "false");
        sb_str(&out, ",\"have_state\":"); sb_str(&out, g_have_state ? "true" : "false");
        sb_str(&out, ",\"latest_seq\":"); sb_u64(&out, g_hist_seq);
        sb_str(&out, ",\"history_count\":"); sb_u64(&out, g_hist_count);
        sb_str(&out, ",\"coach_queue_len\":"); sb_u64(&out, g_coach_q_len);
        sb_str(&out, ",\"state\":{\"seq\":"); sb_u64(&out, g_state_seq);
        sb_str(&out, ",\"fret\":"); sb_u64(&out, g_state_fret);
        sb_str(&out, ",\"strings_mask\":"); sb_u64(&out, g_state_mask);
        sb_str(&out, ",\"strings\":\""); sb_str(&out, state_names);
        sb_str(&out, "\",\"x_mm\":"); sb_i64(&out, g_state_x_mm);
        sb_str(&out, ",\"t_mos_ms\":"); sb_i64(&out, g_state_t_mos_ms);
        sb_str(&out, ",\"rx_ms\":"); sb_i64(&out, g_state_rx_ms);
        sb_str(&out, "},\"counts\":{\"control\":"); sb_u64(&out, g_control_count);
        sb_str(&out, ",\"state\":"); sb_u64(&out, g_state_count);
        sb_str(&out, ",\"strum\":"); sb_u64(&out, g_strum_count);
        sb_str(&out, ",\"play\":"); sb_u64(&out, g_play_count);
        sb_str(&out, ",\"guitar\":"); sb_u64(&out, g_guitar_count);
        sb_str(&out, ",\"shaker\":"); sb_u64(&out, g_shaker_count);
        sb_str(&out, ",\"keys\":"); sb_u64(&out, g_keys_count);
        sb_str(&out, ",\"drums\":"); sb_u64(&out, g_drums_count);
        sb_str(&out, ",\"player\":"); sb_u64(&out, g_player_count);
        sb_str(&out, ",\"coach\":"); sb_u64(&out, g_coach_count);
        sb_str(&out, ",\"fallback\":"); sb_u64(&out, g_fallback_count);
        sb_str(&out, ",\"dedup\":"); sb_u64(&out, g_dedup_count);
        sb_str(&out, ",\"test_strum\":"); sb_u64(&out, g_test_strum_count);
        sb_str(&out, "},\"last_play\":{\"instrument\":\""); sb_str(&out, inst_name(g_last_play_inst));
        sb_str(&out, "\",\"src\":\""); sb_str(&out, g_last_play_src);
        sb_str(&out, "\",\"seq\":"); sb_u64(&out, g_last_play_seq);
        sb_str(&out, ",\"fret\":"); sb_u64(&out, g_last_play_fret);
        sb_str(&out, ",\"pressed_mask\":"); sb_u64(&out, g_last_play_pressed_mask);
        sb_str(&out, ",\"play_mask\":"); sb_u64(&out, g_last_play_mask);
        sb_str(&out, ",\"x_mm\":"); sb_i64(&out, g_last_play_x_mm);
        sb_str(&out, ",\"notes\":\""); sb_str(&out, g_last_play_notes);
        sb_str(&out, "\",\"audio_rc\":"); sb_i64(&out, g_last_audio_rc);
        sb_str(&out, ",\"samples\":"); sb_u64(&out, g_last_audio_samples);
        sb_str(&out, ",\"synth_ms\":"); sb_i64(&out, g_last_synth_ms);
        sb_str(&out, ",\"t_atom_ms\":"); sb_i64(&out, g_last_t_atom_ms);
        sb_str(&out, ",\"t_mos_ms\":"); sb_i64(&out, g_last_t_mos_ms);
        sb_str(&out, ",\"rx_ms\":"); sb_i64(&out, g_last_play_rx_ms);
        sb_str(&out, "}}\n");

        k32_resp_begin(200, "application/json", 16u);
        k32_resp_write(out.buf, out.len);
        k32_resp_end();
        return 200;
    }

    k32_resp_begin(404, "application/json", 16u);
    k32_resp_write("{\"error\":\"not_found\"}\n", 22u);
    k32_resp_end();
    return 404;
}
