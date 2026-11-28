/*
 * airguitar-strum: AtomS3 Lite physical button & RGB LED controller pod
 * for the 3-node kube32 air guitar prototype.
 *
 * Hardware (AtomS3 Lite, kube32.io/board: atoms3-lite, no PSRAM):
 *   - Top/front button: GPIO 41 (active-low, internal pull-up; override via BUTTON_PIN)
 *   - Side button: hardware RST/EN (reboots ESP32-S3 -> pod emits boot reset event)
 *   - WS2812C RGB LED on GPIO 35 via k32_led_set(0, 0xRRGGBB)
 *
 * State machine (zero-latency strumming + fast unlock/reposition):
 *   1. Boot (including side RST button press): state = waiting_ref (calibrated = 0),
 *      LED amber pulse; emits airguitar.control (act=reset) after 300 ms so Mosaico
 *      unlocks back to WAIT FOR REF for fresh positioning from scratch.
 *   2. First short click (< 700 ms): emits airguitar.control (act=calibrate),
 *      transitions to ready (calibrated = 1), LED cyan flash -> steady green.
 *   3. Subsequent short clicks: immediately emits airguitar.strum on release (no
 *      double-click delay), LED warm gold flash -> steady green.
 *   4. Hold >= 700 ms (LONG_PRESS_MS): immediately emits airguitar.control (act=reset),
 *      unlocks back to waiting_ref (calibrated = 0), LED magenta flash -> amber pulse,
 *      and ignores the subsequent release so the next single click locks a fresh ref.
 *
 * HTTP API (for simulator E2E tests and live diagnostics):
 *   GET  / or /status              JSON state & counters
 *   POST /click[?dur=<ms>]         Simulate button click through state machine
 *   POST /calibrate[?recalibrate=1] Emit calibrate/recalibrate control event
 *   POST /strum[?dur=<ms>]         Emit strum event directly
 *   POST /long-press[?dur=<ms>]    Simulate >=700 ms hold unlock/reset
 *   POST /reset                    Reset to waiting_ref and emit reset event
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

#define DEFAULT_BUTTON_PIN   41u
#define DEFAULT_RESET_HOLD_MS 700u
#define BOOT_RESET_DELAY_MS  300u
#define BOOT_RESET_RETRY_MS  1200u
#define DEBOUNCE_MS          20u
#define LED_FLASH_CAL_MS     220u
#define LED_FLASH_STRUM_MS   140u
#define LED_BLINK_PERIOD_MS  500u

/* RGB LED colors (kept moderate brightness for AtomS3 Lite WS2812C) */
#define LED_OFF              0x000000u
#define LED_WAIT_HI          0x381C00u  /* warm amber (waiting for ref) */
#define LED_WAIT_LO          0x0E0600u  /* dim amber */
#define LED_READY            0x002800u  /* steady green (calibrated) */
#define LED_HELD             0x002838u  /* cyan (button pressed) */
#define LED_FLASH_CAL        0x004860u  /* bright cyan-blue (calibrated) */
#define LED_FLASH_RECAL      0x480048u  /* bright magenta (recalibrated) */
#define LED_FLASH_STRUM      0x504010u  /* bright warm gold (strum) */

/* Static buffers (kept small for AtomS3 Lite 80 KiB internal RAM pool) */
static uint8_t  req_buf[384];
static char     ev_buf[AG_MAX_PAYLOAD_BYTES + 1u];
static char     log_buf[192];
static char     resp_buf[320];

/* Configuration */
static uint32_t button_pin = DEFAULT_BUTTON_PIN;
static uint32_t long_press_ms = DEFAULT_RESET_HOLD_MS;

/* Hardware health */
static int8_t   gpio_ready = 0;      /* 1 = configured & readable, -1 = failed */
static int8_t   led_ready = 0;       /* 1 = ok, -1 = unavailable */
static uint32_t last_led_rgb = 0xFFFFFFFFu;

/* Boot reset (so AtomS3 Lite side RST button unlocks Mosaico automatically) */
static uint8_t  boot_reset_pending = 0;
static uint8_t  boot_reset_retries = 0;
static int64_t  boot_reset_at_ms = 0;

/* Debounce & press tracking */
static uint8_t  gpio_sampled = 0;
static uint8_t  btn_pressed = 0;     /* debounced state */
static int8_t   btn_cand = -1;       /* candidate state during debounce */
static int64_t  btn_cand_since_ms = 0;
static int64_t  btn_press_start_ms = 0;
static uint8_t  btn_press_armed = 0; /* 1 only after a real 0->1 press edge */
static uint8_t  long_press_fired = 0;

/* Air guitar controller state */
static uint8_t  calibrated = 0;
static uint32_t seq_counter = 0;
static uint32_t cal_count = 0;
static uint32_t strum_count = 0;
static uint32_t press_count = 0;
static int32_t  last_emit_rc = 0;
static int64_t  last_event_ms = 0;
static uint32_t last_press_dur_ms = 0;

/* LED flash state */
static uint32_t flash_rgb = 0;
static int64_t  flash_until_ms = 0;

/* ---- Minimal freestanding helpers ------------------------------------ */

K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof(req_buf) ? (uint32_t)(uintptr_t)req_buf : 0u;
}

static NOINLINE uint32_t str_len(const char* s) {
    uint32_t n = 0u;
    while (s[n] != '\0') n++;
    return n;
}

static NOINLINE int mem_eq(const char* a, uint32_t alen, const char* b) {
    uint32_t i = 0u;
    while (i < alen && b[i] != '\0') {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return (i == alen && b[i] == '\0') ? 1 : 0;
}

static NOINLINE uint32_t parse_u32(const char* s, uint32_t len, uint32_t def) {
    if (!s || len == 0u) return def;
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return def;
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    return v;
}

static NOINLINE uint32_t env_u32(const char* key, uint32_t def) {
    char tmp[16];
    int32_t n = k32_env_get(key, str_len(key), tmp, sizeof(tmp));
    if (n <= 0) return def;
    return parse_u32(tmp, (uint32_t)n, def);
}

static NOINLINE uint32_t query_u32(const char* q, uint32_t qlen, const char* key, uint32_t def) {
    uint32_t klen = str_len(key);
    for (uint32_t i = 0u; i + klen < qlen; i++) {
        if ((i != 0u && q[i - 1u] != '&') || q[i + klen] != '=') continue;
        uint32_t j = 0u;
        while (j < klen && q[i + j] == key[j]) j++;
        if (j != klen) continue;
        uint32_t start = i + klen + 1u;
        uint32_t end = start;
        while (end < qlen && q[end] != '&') end++;
        return parse_u32(q + start, end - start, def);
    }
    return def;
}

static NOINLINE void log_finish(ag_writer_t* w) {
    if (w->len > 0u) k32_log(log_buf, w->len);
}

/* ---- RGB LED feedback ------------------------------------------------ */

static NOINLINE void set_led_rgb(uint32_t rgb) {
    if (led_ready < 0) return;
    if (rgb == last_led_rgb) return;
    int32_t rc = k32_led_set(0u, rgb);
    if (rc < 0) {
        if (rc == K32_ERR_NODEV || rc == K32_ERR_PERM) {
            led_ready = -1;
        }
        return;
    }
    led_ready = 1;
    last_led_rgb = rgb;
}

static NOINLINE void trigger_flash(uint32_t rgb, uint32_t dur_ms, int64_t now_ms) {
    flash_rgb = rgb;
    flash_until_ms = now_ms + (int64_t)dur_ms;
    set_led_rgb(rgb);
}

static NOINLINE void update_led(int64_t now_ms) {
    if (led_ready < 0) return;
    if (now_ms < flash_until_ms) {
        set_led_rgb(flash_rgb);
        return;
    }
    if (btn_pressed && btn_press_armed) {
        set_led_rgb(long_press_fired ? LED_FLASH_RECAL : LED_HELD);
        return;
    }
    if (calibrated) {
        set_led_rgb(LED_READY);
    } else {
        uint32_t phase = ((uint32_t)now_ms / LED_BLINK_PERIOD_MS) & 1u;
        set_led_rgb(phase ? LED_WAIT_HI : LED_WAIT_LO);
    }
}

/* ---- Event emitters & structured logging ----------------------------- */

static NOINLINE int32_t emit_control(uint32_t action, uint32_t press_ms, const char* src, int64_t now_ms) {
    ag_control_msg_t msg;
    msg.seq = ++seq_counter;
    msg.t_atom_ms = now_ms;
    msg.action = action;
    msg.press_ms = press_ms;

    uint32_t n = ag_encode_control(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_CONTROL, AG_TOPIC_CONTROL_LEN, ev_buf, n) : K32_ERR_TOOBIG;
    last_emit_rc = rc;
    last_event_ms = now_ms;
    last_press_dur_ms = press_ms;

    if (action == AG_CTRL_RESET) {
        calibrated = 0u;
        trigger_flash(LED_FLASH_RECAL, LED_FLASH_CAL_MS, now_ms);
    } else {
        calibrated = 1u;
        cal_count++;
        trigger_flash(action == AG_CTRL_RECALIBRATE ? LED_FLASH_RECAL : LED_FLASH_CAL,
                      LED_FLASH_CAL_MS, now_ms);
    }

    ag_writer_t w;
    ag_w_init(&w, log_buf, sizeof(log_buf));
    ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
    ag_w_str(&w, " ev=control action="); ag_w_str(&w, ag_ctrl_action_name(action));
    ag_w_str(&w, " seq="); ag_w_u64(&w, msg.seq);
    ag_w_str(&w, " state="); ag_w_str(&w, calibrated ? "ready" : "waiting_ref");
    ag_w_str(&w, " dur_ms="); ag_w_u64(&w, press_ms);
    ag_w_str(&w, " src="); ag_w_str(&w, src);
    ag_w_str(&w, " rc="); ag_w_i64(&w, rc);
    log_finish(&w);
    return rc;
}

static NOINLINE int32_t emit_strum(uint32_t press_ms, const char* src, int64_t now_ms) {
    ag_strum_msg_t msg;
    msg.seq = ++seq_counter;
    msg.t_atom_ms = now_ms;
    msg.press_ms = press_ms;
    msg.pluck_mask = 0u;

    uint32_t n = ag_encode_strum(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_STRUM, AG_TOPIC_STRUM_LEN, ev_buf, n) : K32_ERR_TOOBIG;
    last_emit_rc = rc;
    last_event_ms = now_ms;
    last_press_dur_ms = press_ms;
    strum_count++;
    trigger_flash(LED_FLASH_STRUM, LED_FLASH_STRUM_MS, now_ms);

    ag_writer_t w;
    ag_w_init(&w, log_buf, sizeof(log_buf));
    ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
    ag_w_str(&w, " ev=strum seq="); ag_w_u64(&w, msg.seq);
    ag_w_str(&w, " state="); ag_w_str(&w, calibrated ? "ready" : "waiting_ref");
    ag_w_str(&w, " strum_n="); ag_w_u64(&w, strum_count);
    ag_w_str(&w, " dur_ms="); ag_w_u64(&w, press_ms);
    ag_w_str(&w, " src="); ag_w_str(&w, src);
    ag_w_str(&w, " rc="); ag_w_i64(&w, rc);
    log_finish(&w);
    return rc;
}

static NOINLINE int32_t handle_short_click(uint32_t press_ms, const char* src, int64_t now_ms) {
    if (!calibrated) {
        return emit_control(AG_CTRL_CALIBRATE, press_ms, src, now_ms);
    }
    return emit_strum(press_ms, src, now_ms);
}

/* ---- Pod lifecycle --------------------------------------------------- */

K32_EXPORT("k32_init") int32_t k32_init(void) {
    button_pin = env_u32("BUTTON_PIN", DEFAULT_BUTTON_PIN);
    long_press_ms = env_u32("LONG_PRESS_MS", DEFAULT_RESET_HOLD_MS);
    if (long_press_ms < 300u) long_press_ms = 300u;

    int64_t now_ms = k32_time_ms();
    boot_reset_pending = 1u;
    boot_reset_retries = 0u;
    boot_reset_at_ms = now_ms + (int64_t)BOOT_RESET_DELAY_MS;
    int32_t gpio_rc = esp32_gpio_set_mode(button_pin, K32_GPIO_INPUT_PULLUP);
    gpio_ready = (gpio_rc >= 0) ? 1 : -1;

    int32_t led_rc = k32_led_set(0u, LED_WAIT_HI);
    if (led_rc >= 0) {
        led_ready = 1;
        last_led_rgb = LED_WAIT_HI;
    } else {
        led_ready = -1;
    }

    ag_writer_t w;
    ag_w_init(&w, log_buf, sizeof(log_buf));
    ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
    ag_w_str(&w, " ev=init state=waiting_ref pin="); ag_w_u64(&w, button_pin);
    ag_w_str(&w, " gpio_rc="); ag_w_i64(&w, gpio_rc);
    ag_w_str(&w, " led_rc="); ag_w_i64(&w, led_rc);
    ag_w_str(&w, " reset_hold_ms="); ag_w_u64(&w, long_press_ms);
    log_finish(&w);
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();

    /* Emit unlock/reset once shortly after boot (covers side hardware RST button) */
    if (boot_reset_pending && now_ms >= boot_reset_at_ms) {
        if (calibrated) {
            boot_reset_pending = 0u;
        } else {
            int32_t rc = emit_control(AG_CTRL_RESET, 0u, "boot_reset", now_ms);
            if (rc >= 0 || boot_reset_retries >= 1u) {
                boot_reset_pending = 0u;
            } else {
                boot_reset_retries++;
                boot_reset_at_ms = now_ms + (int64_t)BOOT_RESET_RETRY_MS;
            }
        }
    }

    if (gpio_ready > 0) {
        int32_t level = esp32_gpio_read(button_pin);
        if (level < 0) {
            gpio_ready = -1;
            ag_writer_t w;
            ag_w_init(&w, log_buf, sizeof(log_buf));
            ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
            ag_w_str(&w, " ev=gpio_err pin="); ag_w_u64(&w, button_pin);
            ag_w_str(&w, " rc="); ag_w_i64(&w, level);
            log_finish(&w);
        } else {
            /* AtomS3 Lite GPIO 41 button is active-low (0 = pressed) */
            uint8_t raw_pressed = (level == 0) ? 1u : 0u;

            if (!gpio_sampled) {
                gpio_sampled = 1u;
                btn_pressed = raw_pressed;
                btn_cand = -1;
                btn_press_armed = 0u;
            } else if (raw_pressed == btn_pressed) {
                btn_cand = -1;
            } else if (btn_cand != (int8_t)raw_pressed) {
                btn_cand = (int8_t)raw_pressed;
                btn_cand_since_ms = now_ms;
            } else if (now_ms - btn_cand_since_ms >= (int64_t)DEBOUNCE_MS) {
                btn_pressed = raw_pressed;
                btn_cand = -1;

                if (btn_pressed) {
                    /* Debounced press edge */
                    press_count++;
                    btn_press_start_ms = now_ms;
                    btn_press_armed = 1u;
                    long_press_fired = 0u;

                    ag_writer_t w;
                    ag_w_init(&w, log_buf, sizeof(log_buf));
                    ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
                    ag_w_str(&w, " ev=btn_press state="); ag_w_str(&w, calibrated ? "ready" : "waiting_ref");
                    ag_w_str(&w, " press_n="); ag_w_u64(&w, press_count);
                    log_finish(&w);
                } else {
                    /* Debounced release edge */
                    uint32_t dur_ms = 0u;
                    if (btn_press_armed && now_ms >= btn_press_start_ms) {
                        dur_ms = (uint32_t)(now_ms - btn_press_start_ms);
                    }
                    uint8_t was_armed = btn_press_armed;
                    uint8_t was_long = long_press_fired;
                    btn_press_armed = 0u;
                    long_press_fired = 0u;

                    ag_writer_t w;
                    ag_w_init(&w, log_buf, sizeof(log_buf));
                    ag_w_str(&w, "airguitar-strum: t_ms="); ag_w_i64(&w, now_ms);
                    ag_w_str(&w, " ev=btn_release state="); ag_w_str(&w, calibrated ? "ready" : "waiting_ref");
                    ag_w_str(&w, " dur_ms="); ag_w_u64(&w, dur_ms);
                    ag_w_str(&w, " long="); ag_w_u64(&w, was_long);
                    log_finish(&w);

                    if (was_armed && !was_long) {
                        handle_short_click(dur_ms, "gpio", now_ms);
                    }
                }
            }

            /* Hold >= reset_hold_ms unlocks Mosaico back to WAIT FOR REF for fresh positioning */
            if (btn_pressed && btn_press_armed && !long_press_fired) {
                int64_t held_ms = now_ms - btn_press_start_ms;
                if (held_ms >= (int64_t)long_press_ms) {
                    long_press_fired = 1u;
                    emit_control(AG_CTRL_RESET, (uint32_t)held_ms, "gpio_hold", now_ms);
                }
            }
        }
    }

    update_led(now_ms);
    /* Return 1 when GPIO is active (10 ms / 100 Hz responsive polling);
     * return 0 in GPIO-less simulator mode to use manifest tick-interval. */
    return gpio_ready > 0 ? 1 : 0;
}

/* ---- HTTP handler ---------------------------------------------------- */

static NOINLINE void write_status_json(ag_writer_t* w, int64_t now_ms, const char* action_taken, int32_t action_rc) {
    ag_w_str(w, "{\"pod\":\"airguitar-strum\"");
    ag_w_str(w, ",\"state\":\""); ag_w_str(w, calibrated ? "ready" : "waiting_ref"); ag_w_ch(w, '"');
    ag_w_str(w, ",\"calibrated\":"); ag_w_u64(w, calibrated);
    ag_w_str(w, ",\"seq\":"); ag_w_u64(w, seq_counter);
    ag_w_str(w, ",\"calibrations\":"); ag_w_u64(w, cal_count);
    ag_w_str(w, ",\"strums\":"); ag_w_u64(w, strum_count);
    ag_w_str(w, ",\"pressed\":"); ag_w_u64(w, btn_pressed);
    ag_w_str(w, ",\"pin\":"); ag_w_u64(w, button_pin);
    ag_w_str(w, ",\"gpio_ok\":"); ag_w_u64(w, gpio_ready > 0 ? 1u : 0u);
    ag_w_str(w, ",\"led_ok\":"); ag_w_u64(w, led_ready > 0 ? 1u : 0u);
    ag_w_str(w, ",\"t_ms\":"); ag_w_i64(w, now_ms);
    ag_w_str(w, ",\"last_emit_rc\":"); ag_w_i64(w, last_emit_rc);
    if (action_taken) {
        ag_w_str(w, ",\"action\":\""); ag_w_str(w, action_taken); ag_w_ch(w, '"');
        ag_w_str(w, ",\"rc\":"); ag_w_i64(w, action_rc);
    }
    ag_w_ch(w, '}');
}

K32_EXPORT("k32_handle") int32_t k32_handle(uint32_t ptr, uint32_t len) {
    const char* req = (const char*)(uintptr_t)ptr;
    int64_t now_ms = k32_time_ms();

    /* Parse "METHOD SP PATH[?QUERY] LF ..." */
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

    int is_post = mem_eq(method, mlen, "POST");
    int is_get  = mem_eq(method, mlen, "GET");

    int32_t status = 200;
    const char* action = 0;
    int32_t action_rc = 0;

    if ((is_get && (mem_eq(path, plen, "/") || mem_eq(path, plen, "/status")))) {
        action = 0;
    } else if (is_post && mem_eq(path, plen, "/click")) {
        uint32_t dur = query_u32(query, qlen, "dur", 45u);
        uint8_t was_cal = calibrated;
        action_rc = handle_short_click(dur, "http_click", now_ms);
        action = was_cal ? "strum" : "calibrate";
    } else if (is_post && mem_eq(path, plen, "/calibrate")) {
        uint32_t recal = query_u32(query, qlen, "recalibrate", 0u);
        uint32_t dur = query_u32(query, qlen, "dur", recal ? long_press_ms : 45u);
        uint32_t act = recal ? AG_CTRL_RECALIBRATE : AG_CTRL_CALIBRATE;
        action_rc = emit_control(act, dur, "http_cal", now_ms);
        action = recal ? "recalibrate" : "calibrate";
    } else if (is_post && mem_eq(path, plen, "/long-press")) {
        uint32_t dur = query_u32(query, qlen, "dur", long_press_ms);
        if (dur < long_press_ms) dur = long_press_ms;
        action_rc = emit_control(AG_CTRL_RESET, dur, "http_hold", now_ms);
        action = "reset";
    } else if (is_post && mem_eq(path, plen, "/strum")) {
        uint32_t dur = query_u32(query, qlen, "dur", 40u);
        action_rc = emit_strum(dur, "http_strum", now_ms);
        action = "strum";
    } else if (is_post && mem_eq(path, plen, "/reset")) {
        action_rc = emit_control(AG_CTRL_RESET, 0u, "http_reset", now_ms);
        action = "reset";
    } else {
        status = 404;
    }

    ag_writer_t w;
    ag_w_init(&w, resp_buf, sizeof(resp_buf));
    if (status == 404) {
        ag_w_str(&w, "{\"error\":\"not_found\",\"endpoints\":[\"GET /status\",\"POST /click\",\"POST /calibrate\",\"POST /strum\",\"POST /long-press\",\"POST /reset\"]}");
    } else {
        write_status_json(&w, now_ms, action, action_rc);
    }

    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(resp_buf, w.len);
    k32_resp_end();
    return status;
}
