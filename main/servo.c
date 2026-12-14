#include "servo.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"

#include "gpio_map.h"
#include "store.h"

static const char *TAG = "SERVO";

#define LEDC_TIMER LEDC_TIMER_0
#define LEDC_MODE LEDC_LOW_SPEED_MODE
#define LEDC_DUTY_RES LEDC_TIMER_14_BIT
#define LEDC_FREQUENCY 50
#define SERVO_MIN_US 500
#define SERVO_MAX_US 2500
#define SERVO_DEFAULT_GPIO 4
#define BLOB_MAGIC 0x53525632u   // "SRV2"

typedef struct {
    uint8_t active;
    int8_t gpio;
    char side;            // 'L' 'R' 'C'
    uint8_t inv;
    int16_t min, max, trim;
    int16_t angle;        // last commanded logical angle (or speed for continuous)
    char name[SERVO_NAME_LEN];
} servo_t;

typedef struct {
    uint32_t magic;
    servo_t srv[SERVO_MAX];
    uint8_t autoretract;
    int16_t master;
} servo_blob_t;

static servo_t s_srv[SERVO_MAX];
static int8_t s_ledc_ch[SERVO_MAX];
static bool s_autoretract = true;
static int s_master = 90;
static float s_axis_ang[SERVO_MAX];
static bool s_axis_on[SERVO_MAX];
static SemaphoreHandle_t s_lock;

static inline void LOCK(void) { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static inline void UNLOCK(void) { xSemaphoreGiveRecursive(s_lock); }

static bool is_cont(const servo_t *s)
{
    return s->name[0] == 'c' && s->name[1] == '~';
}

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void label_for(int id, char *out, size_t n)
{
    snprintf(out, n, "servo %d", id);
}

// ---- LEDC -----------------------------------------------------------------
static int out_angle(const servo_t *s)
{
    int a = clampi(s->angle, s->min, s->max);
    if (s->inv) a = s->min + s->max - a;
    return clampi(a + s->trim, 0, 180);
}

static uint32_t angle_to_duty(int angle)
{
    uint32_t pulse_us = SERVO_MIN_US + ((SERVO_MAX_US - SERVO_MIN_US) * (uint32_t)angle) / 180;
    return (pulse_us * ((1u << 14) - 1)) / 20000u;
}

static void write_out(int id)
{
    if (s_ledc_ch[id] < 0) return;
    uint32_t duty = angle_to_duty(out_angle(&s_srv[id]));
    ledc_set_duty(LEDC_MODE, (ledc_channel_t)s_ledc_ch[id], duty);
    ledc_update_duty(LEDC_MODE, (ledc_channel_t)s_ledc_ch[id]);
}

static bool attach(int id)
{
    if (s_ledc_ch[id] < 0) {
        int ch = gpiomap_alloc_ledc();
        if (ch < 0) {
            ESP_LOGE(TAG, "LEDC attach servo %d failed: all 8 PWM channels in use", id);
            return false;
        }
        s_ledc_ch[id] = (int8_t)ch;
    }

    ledc_channel_config_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.gpio_num = s_srv[id].gpio;
    cc.speed_mode = LEDC_MODE;
    cc.channel = (ledc_channel_t)s_ledc_ch[id];
    cc.intr_type = LEDC_INTR_DISABLE;
    cc.timer_sel = LEDC_TIMER;
    cc.duty = angle_to_duty(out_angle(&s_srv[id]));
    cc.hpoint = 0;
    esp_err_t e = ledc_channel_config(&cc);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "LEDC attach servo %d GPIO %d failed: %s", id, s_srv[id].gpio, esp_err_to_name(e));
        gpiomap_free_ledc(s_ledc_ch[id]);
        s_ledc_ch[id] = -1;
        return false;
    }
    return true;
}

static void detach(int id, int gpio)
{
    if (s_ledc_ch[id] >= 0) {
        ledc_stop(LEDC_MODE, (ledc_channel_t)s_ledc_ch[id], 0);
        gpiomap_free_ledc(s_ledc_ch[id]);
        s_ledc_ch[id] = -1;
    }
    if (gpio >= 0) gpio_reset_pin((gpio_num_t)gpio);
}

static void sanitize_name(char *dst, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j < SERVO_NAME_LEN - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c > 0x7E) continue;
        dst[j++] = (c == ',') ? ' ' : (char)c;
    }
    dst[j] = 0;
}

static char norm_side(char c)
{
    return (c == 'L' || c == 'R') ? c : 'C';
}

static void defaults(void)
{
    memset(s_srv, 0, sizeof(s_srv));
    s_srv[0].active = 1;
    s_srv[0].gpio = SERVO_DEFAULT_GPIO;
    s_srv[0].side = 'C';
    s_srv[0].min = 0;
    s_srv[0].max = 180;
    s_srv[0].angle = 90;
    strlcpy(s_srv[0].name, "MainClaw", SERVO_NAME_LEN);
    s_autoretract = true;
    s_master = 90;
}

static void load(void)
{
    for (int i = 0; i < SERVO_MAX; i++) s_ledc_ch[i] = -1;

    servo_blob_t b;
    size_t len = sizeof(b);
    if (store_get_blob("servos", &b, &len) && len == sizeof(b) && b.magic == BLOB_MAGIC) {
        memcpy(s_srv, b.srv, sizeof(s_srv));
        s_autoretract = b.autoretract != 0;
        s_master = clampi(b.master, 0, 180);
    } else {
        defaults();
    }
    // Validate what came from flash: unsafe or duplicate pins are dropped.
    for (int i = 0; i < SERVO_MAX; i++) {
        servo_t *s = &s_srv[i];
        s->name[SERVO_NAME_LEN - 1] = 0;
        if (!s->active) continue;
        char err[80];
        s->side = norm_side(s->side);
        if (!gpiomap_can_use(s->gpio, GPM_OWNER_SERVO, i, false, err, sizeof(err))) {
            ESP_LOGW(TAG, "servo %d disabled at boot: %s", i, err);
            s->active = 0;
            continue;
        }
        if (s->min < 0 || s->max > 180 || s->min > s->max) { s->min = 0; s->max = 180; }
        s->trim = (int16_t)clampi(s->trim, -45, 45);
        if (is_cont(s)) { s->min = 0; s->max = 180; s->angle = 90; }
        else s->angle = (int16_t)clampi(s->angle, s->min, s->max);
        char lab[14];
        label_for(i, lab, sizeof(lab));
        gpiomap_claim(s->gpio, GPM_OWNER_SERVO, i, lab);
    }
}

void servo_init(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();

    ledc_timer_config_t t;
    memset(&t, 0, sizeof(t));
    t.speed_mode = LEDC_MODE;
    t.duty_resolution = LEDC_DUTY_RES;
    t.timer_num = LEDC_TIMER;
    t.freq_hz = LEDC_FREQUENCY;
    t.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&t));

    LOCK();
    load();
    for (int i = 0; i < SERVO_MAX; i++) {
        if (s_srv[i].active && !attach(i)) {
            gpiomap_release(s_srv[i].gpio);
            s_srv[i].active = 0;
        }
    }
    UNLOCK();
    ESP_LOGI(TAG, "servo manager ready");
}

int servo_find_by_gpio(int gpio)
{
    int found = -1;
    LOCK();
    for (int i = 0; i < SERVO_MAX; i++) {
        if (s_srv[i].active && s_srv[i].gpio == gpio) {
            found = i;
            break;
        }
    }
    UNLOCK();
    return found;
}

int servo_get_gpio(int id)
{
    int g = -1;
    LOCK();
    if (id >= 0 && id < SERVO_MAX && s_srv[id].active) {
        g = s_srv[id].gpio;
    }
    UNLOCK();
    return g;
}

// ---- configuration -----------------------------------------------------------
bool servo_add(int gpio, char side, int mn, int mx, bool inv, const char *name,
               int *out_id, char *err, size_t err_sz)
{
    bool ok = false;
    LOCK();
    int id = -1;
    for (int i = 0; i < SERVO_MAX; i++) {
        if (!s_srv[i].active) { id = i; break; }
    }
    if (id < 0) {
        snprintf(err, err_sz, "maximum of %d servos reached", SERVO_MAX);
    } else if (gpiomap_can_use(gpio, GPM_OWNER_SERVO, id, false, err, err_sz)) {
        servo_t *s = &s_srv[id];
        memset(s, 0, sizeof(*s));
        sanitize_name(s->name, name);
        s->gpio = (int8_t)gpio;
        s->side = norm_side(side);
        s->inv = inv ? 1 : 0;
        mn = clampi(mn, 0, 180);
        mx = clampi(mx, 0, 180);
        if (mn > mx) { int t = mn; mn = mx; mx = t; }
        if (is_cont(s)) { mn = 0; mx = 180; }
        s->min = (int16_t)mn;
        s->max = (int16_t)mx;
        s->trim = 0;
        s->angle = is_cont(s) ? 90 : (int16_t)mn;
        s->active = 1;
        if (attach(id)) {
            char lab[14];
            label_for(id, lab, sizeof(lab));
            gpiomap_claim(gpio, GPM_OWNER_SERVO, id, lab);
            if (out_id) *out_id = id;
            ok = true;
            store_request_save();
        } else {
            s->active = 0;
            snprintf(err, err_sz, "could not start PWM on GPIO %d (all 8 channels may be busy)", gpio);
        }
    }
    UNLOCK();
    return ok;
}

bool servo_cfg(int id, int gpio, char side, int mn, int mx, int trim, bool inv,
               const char *name, char *err, size_t err_sz)
{
    bool ok = false;
    LOCK();
    if (id < 0 || id >= SERVO_MAX || !s_srv[id].active) {
        snprintf(err, err_sz, "servo %d does not exist", id);
    } else if (gpiomap_can_use(gpio, GPM_OWNER_SERVO, id, false, err, err_sz)) {
        servo_t *s = &s_srv[id];
        int old_gpio = s->gpio;
        sanitize_name(s->name, name);
        s->side = norm_side(side);
        s->inv = inv ? 1 : 0;
        mn = clampi(mn, 0, 180);
        mx = clampi(mx, 0, 180);
        if (mn > mx) { int t = mn; mn = mx; mx = t; }
        if (is_cont(s)) { mn = 0; mx = 180; }
        s->min = (int16_t)mn;
        s->max = (int16_t)mx;
        s->trim = (int16_t)clampi(trim, -45, 45);
        s->angle = is_cont(s) ? 90 : (int16_t)clampi(s->angle, mn, mx);
        if (gpio != old_gpio) {
            detach(id, old_gpio);
            gpiomap_release(old_gpio);
            s->gpio = (int8_t)gpio;
            if (!attach(id)) {
                s->gpio = (int8_t)old_gpio;
                attach(id);
                char lab[14];
                label_for(id, lab, sizeof(lab));
                gpiomap_claim(old_gpio, GPM_OWNER_SERVO, id, lab);
                snprintf(err, err_sz, "could not start PWM on GPIO %d", gpio);
                UNLOCK();
                return false;
            }
            char lab[14];
            label_for(id, lab, sizeof(lab));
            gpiomap_claim(gpio, GPM_OWNER_SERVO, id, lab);
        }
        write_out(id);
        s_axis_on[id] = false;
        store_request_save();
        ok = true;
    }
    UNLOCK();
    return ok;
}

bool servo_del(int id, char *err, size_t err_sz)
{
    bool ok = false;
    LOCK();
    if (id < 0 || id >= SERVO_MAX || !s_srv[id].active) {
        snprintf(err, err_sz, "servo %d does not exist", id);
    } else {
        detach(id, s_srv[id].gpio);
        gpiomap_release(s_srv[id].gpio);
        memset(&s_srv[id], 0, sizeof(s_srv[id]));
        s_axis_on[id] = false;
        store_request_save();
        ok = true;
    }
    UNLOCK();
    return ok;
}

// ---- motion ------------------------------------------------------------------
static void set_locked(int id, int angle)
{
    servo_t *s = &s_srv[id];
    s->angle = (int16_t)clampi(angle, s->min, s->max);
    write_out(id);
}

bool servo_set(int id, int angle)
{
    bool ok = false;
    LOCK();
    if (id >= 0 && id < SERVO_MAX && s_srv[id].active) {
        set_locked(id, clampi(angle, 0, 180));
        s_axis_on[id] = false;
        ok = true;
    }
    UNLOCK();
    return ok;
}

void servo_set_master(int angle)
{
    LOCK();
    s_master = clampi(angle, 0, 180);
    for (int i = 0; i < SERVO_MAX; i++) {
        if (s_srv[i].active && !is_cont(&s_srv[i])) {
            set_locked(i, s_master);
            s_axis_on[i] = false;
        }
    }
    UNLOCK();
}

void servo_nudge(int delta)
{
    LOCK();
    int a = s_master + delta;
    servo_set_master(a);
    UNLOCK();
}

void servo_set_side(char side, int angle)
{
    LOCK();
    for (int i = 0; i < SERVO_MAX; i++) {
        servo_t *s = &s_srv[i];
        if (!s->active || is_cont(s)) continue;
        if (side == 'C' || s->side == side || s->side == 'C') {
            set_locked(i, clampi(angle, 0, 180));
            s_axis_on[i] = false;
        }
    }
    UNLOCK();
}

void servo_side_trim_nudge(char side, int delta)
{
    LOCK();
    for (int i = 0; i < SERVO_MAX; i++) {
        servo_t *s = &s_srv[i];
        if (!s->active) continue;
        if (s->side == side || s->side == 'C') {
            s->trim = (int16_t)clampi(s->trim + delta, -45, 45);
            write_out(i);
        }
    }
    store_request_save();
    UNLOCK();
}

bool servo_autoretract_op(int op)
{
    LOCK();
    if (op == 2) s_autoretract = !s_autoretract;
    else s_autoretract = (op != 0);
    store_request_save();
    bool r = s_autoretract;
    UNLOCK();
    return r;
}

bool servo_autoretract(void) { return s_autoretract; }
int servo_master(void) { return s_master; }

void servo_axis(int id, float v)
{
    LOCK();
    if (id >= 0 && id < SERVO_MAX && s_srv[id].active) {
        servo_t *s = &s_srv[id];
        if (is_cont(s)) {
            int a = 90 + (int)lroundf(v * 90.0f);
            if (a != s->angle) set_locked(id, a);
        } else if (fabsf(v) > 0.001f) {
            if (!s_axis_on[id]) {
                s_axis_ang[id] = (float)s->angle;
                s_axis_on[id] = true;
            }
            s_axis_ang[id] += v * 1.2f;     // up to ~120 deg/s at full deflection (100 Hz tick)
            if (s_axis_ang[id] < s->min) s_axis_ang[id] = s->min;
            if (s_axis_ang[id] > s->max) s_axis_ang[id] = s->max;
            int a = (int)lroundf(s_axis_ang[id]);
            if (a != s->angle) set_locked(id, a);
        } else if (s_axis_on[id]) {
            s_axis_on[id] = false;
            if (s_autoretract) set_locked(id, s->min);
        }
    }
    UNLOCK();
}

// ---- telemetry / persistence -------------------------------------------------
void servo_dump(servo_emit_fn emit, void *ctx)
{
    char line[96];
    LOCK();
    for (int i = 0; i < SERVO_MAX; i++) {
        const servo_t *s = &s_srv[i];
        if (s->active) {
            snprintf(line, sizeof(line), "SRV:%d,1,%d,%c,%d,%d,%d,%d,%d,%s", i, s->gpio, s->side, s->angle,
                     s->trim, s->min, s->max, s->inv, s->name);
        } else {
            snprintf(line, sizeof(line), "SRV:%d,0,-1,C,0,0,0,180,0,", i);
        }
        emit(ctx, line);
    }
    UNLOCK();
    emit(ctx, "SRVDONE");
}

void servo_save(void)
{
    servo_blob_t b;
    memset(&b, 0, sizeof(b));
    LOCK();
    b.magic = BLOB_MAGIC;
    memcpy(b.srv, s_srv, sizeof(s_srv));
    b.autoretract = s_autoretract ? 1 : 0;
    b.master = (int16_t)s_master;
    UNLOCK();
    store_set_blob("servos", &b, sizeof(b));
}