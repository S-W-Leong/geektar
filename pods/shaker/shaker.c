/*
 * geektar-shaker: AtomS3 Lite rhythm egg-shaker pod for the kube32 live jam band.
 *
 * Targets AtomS3 Lite (kube32.io/board: atoms3-lite, no PSRAM, 80 KiB pod pool):
 *   - Dual-mode sensing:
 *     1) Optional Grove I2C0 IMU auto-probe (MPU6886 0x68, BMI270 0x69, QMI8658 0x6B):
 *        integer high-pass jerk detector + 70 ms debounce -> velocity-scaled
 *        airguitar.shaker events with forward/back accent.
 *     2) Always-active GPIO 41 button tactile egg-shaker (works on bare AtomS3 Lite):
 *        press -> accented forward-shake (accent=1, vel=95),
 *        release -> soft back-shake (accent=0, vel=55).
 *   - WS2812C RGB LED on GPIO 35 flashes warm gold (accent=1) / cyan (accent=0)
 *     scaled by shake velocity.
 *   - HTTP API (port 7000): GET /status, POST /shake[?vel=90&accent=1]
 */
#include "runtime/k32_app_abi.h"
#include "../common/airguitar_proto.h"

#define NOINLINE __attribute__((noinline))

#define DEFAULT_BUTTON_PIN   41u
#define DEBOUNCE_MS          15u
#define IMU_SHAKE_DEBOUNCE   70u
#define IMU_JERK_THRESH      2200   /* ~0.55g in 1/4096g L1 units */
#define LED_FLASH_MS         110u
#define LED_IDLE_RGB         0x001016u

/* Detected IMU kind */
#define IMU_NONE     0u
#define IMU_MPU6886  1u  /* I2C 0x68 */
#define IMU_BMI270   2u  /* I2C 0x69 */
#define IMU_QMI8658  3u  /* I2C 0x6B */

/* Compact static buffers for AtomS3 Lite 80 KiB pool (linear cap 4 KiB) */
static uint8_t  req_buf[384];
static char     ev_buf[AG_MAX_PAYLOAD_BYTES + 1u];
static char     log_buf[192];
static char     resp_buf[320];

static uint32_t button_pin = DEFAULT_BUTTON_PIN;
static int8_t   gpio_ready = 0;
static int8_t   led_ready = 0;
static uint32_t last_led_rgb = 0xFFFFFFFFu;
static uint32_t flash_rgb = 0u;
static int64_t  flash_until_ms = 0;

/* Button debounce */
static uint8_t  gpio_sampled = 0u;
static uint8_t  btn_pressed = 0u;
static int8_t   btn_cand = -1;
static int64_t  btn_cand_since_ms = 0;

/* Optional I2C IMU state (pure integer high-pass jerk filter) */
static uint8_t  imu_kind = IMU_NONE;
static uint8_t  imu_addr = 0u;
static uint8_t  imu_primed = 0u;
static int32_t  ema_x = 0, ema_y = 0, ema_z = 4096;
static int64_t  last_imu_shake_ms = 0;

/* Counters */
static uint32_t seq_counter = 0u;
static uint32_t shake_count = 0u;
static uint8_t  last_vel = 0u;
static uint8_t  last_accent = 0u;
static int32_t  last_emit_rc = 0;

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

static NOINLINE int starts_with(const char* s, uint32_t slen, const char* pfx) {
    uint32_t i = 0u;
    while (pfx[i] != '\0') {
        if (i >= slen || s[i] != pfx[i]) return 0;
        i++;
    }
    return 1;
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

static NOINLINE uint32_t query_u32(const char* q, uint32_t qlen, const char* key, uint32_t def) {
    uint32_t klen = str_len(key);
    for (uint32_t i = 0u; i + klen < qlen; i++) {
        if ((i != 0u && q[i - 1u] != '&') || q[i + klen] != '=') continue;
        uint32_t j = 0u;
        while (j < klen && q[i + j] == key[j]) j++;
        if (j != klen) continue;
        uint32_t st = i + klen + 1u, en = st;
        while (en < qlen && q[en] != '&') en++;
        return parse_u32(q + st, en - st, def);
    }
    return def;
}

static NOINLINE void log_finish(ag_writer_t* w) {
    if (w->len > 0u) k32_log(log_buf, w->len);
}

/* ---- RGB LED --------------------------------------------------------- */

static NOINLINE void set_led_rgb(uint32_t rgb) {
    if (led_ready < 0 || rgb == last_led_rgb) return;
    int32_t rc = k32_led_set(0u, rgb);
    if (rc < 0) {
        if (rc == K32_ERR_NODEV || rc == K32_ERR_PERM) led_ready = -1;
        return;
    }
    led_ready = 1;
    last_led_rgb = rgb;
}

static NOINLINE void flash_shake_led(uint8_t vel, uint8_t accent, int64_t now_ms) {
    uint32_t scale = (uint32_t)vel;
    if (scale < 20u) scale = 20u;
    if (scale > 100u) scale = 100u;
    uint32_t r, g, b;
    if (accent) {
        /* Warm gold proportional to velocity */
        r = (0x58u * scale) / 100u;
        g = (0x3Au * scale) / 100u;
        b = (0x08u * scale) / 100u;
    } else {
        /* Cool cyan proportional to velocity */
        r = (0x08u * scale) / 100u;
        g = (0x44u * scale) / 100u;
        b = (0x54u * scale) / 100u;
    }
    flash_rgb = (r << 16) | (g << 8) | b;
    flash_until_ms = now_ms + (int64_t)LED_FLASH_MS;
    set_led_rgb(flash_rgb);
}

/* ---- Optional Grove I2C0 IMU probe & poll ---------------------------- */

static NOINLINE int i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val) {
    uint8_t tx[2] = { reg, val };
    return esp32_i2c_write(0u, addr, tx, 2u) == 2 ? 1 : 0;
}

static NOINLINE int i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t* dst, uint32_t len) {
    if (esp32_i2c_write(0u, addr, &reg, 1u) != 1) return 0;
    return esp32_i2c_read(0u, addr, dst, len) == (int32_t)len ? 1 : 0;
}

static NOINLINE const char* imu_name(uint8_t kind) {
    if (kind == IMU_MPU6886) return "mpu6886";
    if (kind == IMU_BMI270)  return "bmi270";
    if (kind == IMU_QMI8658) return "qmi8658";
    return "none";
}

static NOINLINE void probe_imu(void) {
    uint8_t id = 0u;
    /* Probe MPU6886 / MPU6050 at 0x68 */
    if (i2c_read_regs(0x68u, 0x75u, &id, 1u) && (id == 0x19u || id == 0x68u)) {
        (void)i2c_write_reg(0x68u, 0x6Bu, 0x00u); /* wake */
        (void)i2c_write_reg(0x68u, 0x1Cu, 0x10u); /* +/-8g (4096 LSB/g) */
        imu_kind = IMU_MPU6886;
        imu_addr = 0x68u;
        return;
    }
    /* Probe BMI270 at 0x69 */
    if (i2c_read_regs(0x69u, 0x00u, &id, 1u) && id == 0x24u) {
        (void)i2c_write_reg(0x69u, 0x7Cu, 0x00u); /* PWR_CONF: disable adv power save */
        (void)i2c_write_reg(0x69u, 0x7Du, 0x04u); /* PWR_CTRL: acc enable */
        (void)i2c_write_reg(0x69u, 0x41u, 0x02u); /* ACC_RANGE: +/-8g */
        imu_kind = IMU_BMI270;
        imu_addr = 0x69u;
        return;
    }
    /* Probe QMI8658 at 0x6B */
    if (i2c_read_regs(0x6Bu, 0x00u, &id, 1u) && id == 0x05u) {
        (void)i2c_write_reg(0x6Bu, 0x02u, 0x60u); /* CTRL1: auto-inc */
        (void)i2c_write_reg(0x6Bu, 0x03u, 0x25u); /* CTRL2: +/-8g, 250Hz */
        (void)i2c_write_reg(0x6Bu, 0x08u, 0x01u); /* CTRL7: acc enable */
        imu_kind = IMU_QMI8658;
        imu_addr = 0x6Bu;
        return;
    }
    imu_kind = IMU_NONE;
    imu_addr = 0u;
}

static NOINLINE int read_imu_accel(int32_t* ax, int32_t* ay, int32_t* az) {
    uint8_t raw[6];
    if (imu_kind == IMU_MPU6886) {
        if (!i2c_read_regs(imu_addr, 0x3Bu, raw, 6u)) return 0;
        *ax = (int16_t)(((uint16_t)raw[0] << 8) | raw[1]);
        *ay = (int16_t)(((uint16_t)raw[2] << 8) | raw[3]);
        *az = (int16_t)(((uint16_t)raw[4] << 8) | raw[5]);
        return 1;
    }
    if (imu_kind == IMU_BMI270 || imu_kind == IMU_QMI8658) {
        uint8_t reg = (imu_kind == IMU_BMI270) ? 0x0Cu : 0x35u;
        if (!i2c_read_regs(imu_addr, reg, raw, 6u)) return 0;
        *ax = (int16_t)(((uint16_t)raw[1] << 8) | raw[0]);
        *ay = (int16_t)(((uint16_t)raw[3] << 8) | raw[2]);
        *az = (int16_t)(((uint16_t)raw[5] << 8) | raw[4]);
        return 1;
    }
    return 0;
}

/* ---- Emit shaker event ----------------------------------------------- */

static NOINLINE int32_t emit_shake(uint8_t vel, uint8_t accent, const char* src, int64_t now_ms) {
    ag_shaker_msg_t msg;
    msg.seq = ++seq_counter;
    msg.vel = ag_clamp_vel(vel);
    msg.accent = accent ? 1u : 0u;
    msg.t_dev_ms = now_ms;

    uint32_t n = ag_encode_shaker(ev_buf, sizeof(ev_buf), &msg);
    int32_t rc = (n > 0u) ? k32_event_emit(AG_TOPIC_SHAKER, AG_TOPIC_SHAKER_LEN, ev_buf, n) : K32_ERR_TOOBIG;
    last_emit_rc = rc;
    last_vel = msg.vel;
    last_accent = msg.accent;
    shake_count++;
    flash_shake_led(msg.vel, msg.accent, now_ms);

    ag_writer_t w;
    ag_w_init(&w, log_buf, sizeof(log_buf));
    ag_w_str(&w, "geektar-shaker: t_ms="); ag_w_i64(&w, now_ms);
    ag_w_str(&w, " ev=shake seq="); ag_w_u64(&w, msg.seq);
    ag_w_str(&w, " vel="); ag_w_u64(&w, msg.vel);
    ag_w_str(&w, " accent="); ag_w_u64(&w, msg.accent);
    ag_w_str(&w, " src="); ag_w_str(&w, src);
    ag_w_str(&w, " rc="); ag_w_i64(&w, rc);
    log_finish(&w);
    return rc;
}

/* ---- Pod lifecycle --------------------------------------------------- */

K32_EXPORT("k32_init") int32_t k32_init(void) {
    char tmp[16];
    int32_t elen = k32_env_get("BUTTON_PIN", 10u, tmp, sizeof(tmp));
    button_pin = (elen > 0) ? parse_u32(tmp, (uint32_t)elen, DEFAULT_BUTTON_PIN) : DEFAULT_BUTTON_PIN;

    int64_t now_ms = k32_time_ms();
    int32_t gpio_rc = esp32_gpio_set_mode(button_pin, K32_GPIO_INPUT_PULLUP);
    gpio_ready = (gpio_rc >= 0) ? 1 : -1;

    int32_t led_rc = k32_led_set(0u, LED_IDLE_RGB);
    if (led_rc >= 0) {
        led_ready = 1;
        last_led_rgb = LED_IDLE_RGB;
    } else {
        led_ready = -1;
    }

    probe_imu();

    ag_writer_t w;
    ag_w_init(&w, log_buf, sizeof(log_buf));
    ag_w_str(&w, "geektar-shaker: t_ms="); ag_w_i64(&w, now_ms);
    ag_w_str(&w, " ev=init pin="); ag_w_u64(&w, button_pin);
    ag_w_str(&w, " gpio_rc="); ag_w_i64(&w, gpio_rc);
    ag_w_str(&w, " led_rc="); ag_w_i64(&w, led_rc);
    ag_w_str(&w, " imu="); ag_w_str(&w, imu_name(imu_kind));
    log_finish(&w);
    return 0;
}

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t uptime_ms) {
    (void)uptime_ms;
    int64_t now_ms = k32_time_ms();

    /* 1. Optional I2C IMU physical shake detection */
    if (imu_kind != IMU_NONE) {
        int32_t ax = 0, ay = 0, az = 0;
        if (read_imu_accel(&ax, &ay, &az)) {
            if (!imu_primed) {
                ema_x = ax; ema_y = ay; ema_z = az;
                imu_primed = 1u;
            } else {
                int32_t dx = ax - ema_x;
                int32_t dy = ay - ema_y;
                int32_t dz = az - ema_z;
                ema_x = (ema_x * 7 + ax) / 8;
                ema_y = (ema_y * 7 + ay) / 8;
                ema_z = (ema_z * 7 + az) / 8;
                int32_t adx = dx < 0 ? -dx : dx;
                int32_t ady = dy < 0 ? -dy : dy;
                int32_t adz = dz < 0 ? -dz : dz;
                int32_t mag = adx + ady + adz;
                if (mag >= IMU_JERK_THRESH && (now_ms - last_imu_shake_ms) >= (int64_t)IMU_SHAKE_DEBOUNCE) {
                    last_imu_shake_ms = now_ms;
                    int32_t vel = 45 + ((mag - IMU_JERK_THRESH) * 55) / 8000;
                    if (vel > 100) vel = 100;
                    uint8_t accent = (dx + dy + dz >= 0) ? 1u : 0u;
                    emit_shake((uint8_t)vel, accent, "imu", now_ms);
                }
            }
        }
    }

    /* 2. Tactile GPIO 41 button egg-shaker (press = accented forward, release = soft back) */
    if (gpio_ready > 0) {
        int32_t level = esp32_gpio_read(button_pin);
        if (level < 0) {
            gpio_ready = -1;
        } else {
            uint8_t raw_pressed = (level == 0) ? 1u : 0u;
            if (!gpio_sampled) {
                gpio_sampled = 1u;
                btn_pressed = raw_pressed;
                btn_cand = -1;
            } else if (raw_pressed == btn_pressed) {
                btn_cand = -1;
            } else if (btn_cand != (int8_t)raw_pressed) {
                btn_cand = (int8_t)raw_pressed;
                btn_cand_since_ms = now_ms;
            } else if (now_ms - btn_cand_since_ms >= (int64_t)DEBOUNCE_MS) {
                btn_pressed = raw_pressed;
                btn_cand = -1;
                if (btn_pressed) {
                    emit_shake(95u, 1u, "btn_down", now_ms);
                } else {
                    emit_shake(55u, 0u, "btn_up", now_ms);
                }
            }
        }
    }

    if (led_ready >= 0 && now_ms >= flash_until_ms) {
        set_led_rgb(LED_IDLE_RGB);
    }
    return (gpio_ready > 0 || imu_kind != IMU_NONE) ? 1 : 0;
}

/* ---- HTTP handler ---------------------------------------------------- */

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

    /* Strip optional Ingress prefixes */
    if (starts_with(path, plen, "/airguitar/shaker")) { path += 17; plen -= 17; }
    else if (starts_with(path, plen, "/shaker"))      { path += 7;  plen -= 7;  }
    if (plen == 0u) { path = "/"; plen = 1u; }

    int is_post = mem_eq(method, mlen, "POST");
    int is_get  = mem_eq(method, mlen, "GET");

    int32_t status = 200;
    int32_t rc = 0;
    int did_shake = 0;

    if (is_get && (mem_eq(path, plen, "/") || mem_eq(path, plen, "/status"))) {
        did_shake = 0;
    } else if (is_post && mem_eq(path, plen, "/shake")) {
        uint32_t vel = query_u32(query, qlen, "vel", 90u);
        uint32_t acc = query_u32(query, qlen, "accent", 1u);
        rc = emit_shake(ag_clamp_vel(vel), acc ? 1u : 0u, "http", now_ms);
        did_shake = 1;
    } else {
        status = 404;
    }

    ag_writer_t w;
    ag_w_init(&w, resp_buf, sizeof(resp_buf));
    if (status == 404) {
        ag_w_str(&w, "{\"error\":\"not_found\",\"endpoints\":[\"GET /status\",\"POST /shake?vel=90&accent=1\"]}");
    } else {
        ag_w_str(&w, "{\"pod\":\"geektar-shaker\",\"seq\":"); ag_w_u64(&w, seq_counter);
        ag_w_str(&w, ",\"shakes\":"); ag_w_u64(&w, shake_count);
        ag_w_str(&w, ",\"vel\":"); ag_w_u64(&w, last_vel);
        ag_w_str(&w, ",\"accent\":"); ag_w_u64(&w, last_accent);
        ag_w_str(&w, ",\"imu\":\""); ag_w_str(&w, imu_name(imu_kind)); ag_w_ch(&w, '"');
        ag_w_str(&w, ",\"gpio_ok\":"); ag_w_u64(&w, gpio_ready > 0 ? 1u : 0u);
        ag_w_str(&w, ",\"led_ok\":"); ag_w_u64(&w, led_ready > 0 ? 1u : 0u);
        ag_w_str(&w, ",\"t_ms\":"); ag_w_i64(&w, now_ms);
        ag_w_str(&w, ",\"rc\":"); ag_w_i64(&w, did_shake ? rc : last_emit_rc);
        ag_w_ch(&w, '}');
    }

    k32_resp_begin(status, "application/json", 16u);
    k32_resp_write(resp_buf, w.len);
    k32_resp_end();
    return status;
}
