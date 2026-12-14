#include "joystick.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

#include "cmd.h"
#include "gpio_map.h"
#include "hid_mouse.h"
#include "motor.h"
#include "servo.h"
#include "store.h"

static const char *TAG = "JOY";

#define BLOB_MAGIC 0x4A4F5932u   // "JOY2"
#define ACT_LEN 40
#define AX_LEN 16

static const char *ROLE_NAMES[JOY_PINS] = {"vrx", "vry", "sw", "k1", "k2", "k3", "k4"};

typedef struct {
    uint32_t magic;
    int8_t pin[JOY_PINS];
    uint8_t en, invx, invy, swap, bl, out;
    uint8_t dz;     // dead zone in percent
    uint8_t spd;    // cursor speed 1..30
    char ax[AX_LEN];
    char ay[AX_LEN];
    char act[JOY_BUTTONS][ACT_LEN];
} joy_cfg_t;

typedef enum {
    A_NONE, A_LEFT, A_RIGHT, A_MIDDLE, A_BACK, A_FWD, A_SCROLL_UP, A_SCROLL_DN, A_SLOW, A_FAST, A_RECENTER, A_CMD
} act_t;

typedef enum { T_NONE, T_MOUSE_X, T_MOUSE_Y, T_WHEEL_V, T_WHEEL_H, T_SERVO, T_MOTOR } axis_t;

static const struct { const char *name; act_t a; } ACTS[] = {
    {"none", A_NONE},          {"mouse_left", A_LEFT},     {"mouse_right", A_RIGHT},
    {"mouse_middle", A_MIDDLE}, {"mouse_back", A_BACK},     {"mouse_fwd", A_FWD},
    {"scroll_up", A_SCROLL_UP}, {"scroll_down", A_SCROLL_DN}, {"slow", A_SLOW},
    {"fast", A_FAST},          {"recenter", A_RECENTER},
};

static joy_cfg_t s_cfg;
static SemaphoreHandle_t s_lock;
static adc_oneshot_unit_handle_t s_adc = NULL;
static volatile bool s_need_cal = true;
static int s_cx = 2048, s_cy = 2048;

static void defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.magic = BLOB_MAGIC;
    for (int i = 0; i < JOY_PINS; i++) s_cfg.pin[i] = -1;   // no joystick until the user adds one
    s_cfg.en = 1;
    s_cfg.dz = 12;
    s_cfg.spd = 8;
    s_cfg.out = HID_OUT_BOTH;
    strlcpy(s_cfg.ax, "mouse_x", AX_LEN);
    strlcpy(s_cfg.ay, "mouse_y", AX_LEN);
    strlcpy(s_cfg.act[0], "mouse_left", ACT_LEN);
    strlcpy(s_cfg.act[1], "mouse_right", ACT_LEN);
    strlcpy(s_cfg.act[2], "mouse_middle", ACT_LEN);
    strlcpy(s_cfg.act[3], "scroll_up", ACT_LEN);
    strlcpy(s_cfg.act[4], "scroll_down", ACT_LEN);
}

// ---- parsing helpers ------------------------------------------------------------
static bool valid_action(const char *s)
{
    if (strncmp(s, "cmd:", 4) == 0) {
        size_t n = strlen(s + 4);
        return n > 0 && n < ACT_LEN - 4;
    }
    for (size_t i = 0; i < sizeof(ACTS) / sizeof(ACTS[0]); i++) {
        if (strcmp(s, ACTS[i].name) == 0) return true;
    }
    return false;
}

static act_t parse_action(const char *s)
{
    if (strncmp(s, "cmd:", 4) == 0) return A_CMD;
    for (size_t i = 0; i < sizeof(ACTS) / sizeof(ACTS[0]); i++) {
        if (strcmp(s, ACTS[i].name) == 0) return ACTS[i].a;
    }
    return A_NONE;
}

static bool valid_axis(const char *s)
{
    if (!strcmp(s, "none") || !strcmp(s, "mouse_x") || !strcmp(s, "mouse_y") ||
        !strcmp(s, "wheel_v") || !strcmp(s, "wheel_h")) return true;
    if (strncmp(s, "servo:", 6) == 0 && s[6] >= '0' && s[6] < ('0' + SERVO_MAX) && s[7] == 0) return true;
    if (strncmp(s, "motor:", 6) == 0 && s[6] >= '0' && s[6] < ('0' + MOTOR_MAX) && s[7] == 0) return true;
    return false;
}

static axis_t parse_axis(const char *s, int *target_id)
{
    *target_id = -1;
    if (!strcmp(s, "mouse_x")) return T_MOUSE_X;
    if (!strcmp(s, "mouse_y")) return T_MOUSE_Y;
    if (!strcmp(s, "wheel_v")) return T_WHEEL_V;
    if (!strcmp(s, "wheel_h")) return T_WHEEL_H;
    if (strncmp(s, "servo:", 6) == 0) { *target_id = s[6] - '0'; return T_SERVO; }
    if (strncmp(s, "motor:", 6) == 0) { *target_id = s[6] - '0'; return T_MOTOR; }
    return T_NONE;
}

// ---- hardware setup ---------------------------------------------------------------
static void setup_hw_locked(void)
{
    for (int i = 0; i < 2; i++) {
        int pin = s_cfg.pin[i];
        if (pin < 0) continue;
        adc_unit_t unit;
        adc_channel_t ch;
        if (adc_oneshot_io_to_channel(pin, &unit, &ch) == ESP_OK && unit == ADC_UNIT_1) {
            adc_oneshot_chan_cfg_t cc = {
                .atten = ADC_ATTEN_DB_12,
                .bitwidth = ADC_BITWIDTH_12,
            };
            adc_oneshot_config_channel(s_adc, ch, &cc);
        }
    }
    for (int i = 2; i < JOY_PINS; i++) {
        int pin = s_cfg.pin[i];
        if (pin < 0) continue;
        gpio_config_t io;
        memset(&io, 0, sizeof(io));
        io.pin_bit_mask = 1ULL << pin;
        io.mode = GPIO_MODE_INPUT;
        io.pull_up_en = s_cfg.bl ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE;
        io.pull_down_en = s_cfg.bl ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
        io.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io);
    }
    hid_set_output(s_cfg.out);
    s_need_cal = true;
}

static bool adc_channel_of(int pin, adc_channel_t *ch)
{
    adc_unit_t unit;
    return pin >= 0 && adc_oneshot_io_to_channel(pin, &unit, ch) == ESP_OK && unit == ADC_UNIT_1;
}

static int read_axis(int pin)
{
    adc_channel_t ch;
    if (!adc_channel_of(pin, &ch)) return -1;
    int sum = 0, n = 0;
    for (int i = 0; i < 4; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, ch, &raw) == ESP_OK) { sum += raw; n++; }
    }
    return n ? sum / n : -1;
}

static float norm_axis(int raw, int center)
{
    if (raw < 0) return 0.0f;
    float d = (float)(raw - center);
    float span = d >= 0 ? (float)(4095 - center) : (float)center;
    if (span < 300.0f) span = 300.0f;
    float v = d / span;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return v;
}

static float shape(float v, float dz, bool inv)
{
    if (inv) v = -v;
    float a = fabsf(v);
    if (a < dz) return 0.0f;
    a = (a - dz) / (1.0f - dz);
    a = a * (0.3f + 0.7f * a);         // gentle curve: fine control near the centre
    return v < 0 ? -a : a;
}

// ---- main loop -------------------------------------------------------------------------
static void calibrate(const joy_cfg_t *c)
{
    long sx = 0, sy = 0;
    int nx = 0, ny = 0;
    for (int i = 0; i < 32; i++) {
        int x = read_axis(c->pin[0]);
        int y = read_axis(c->pin[1]);
        if (x >= 0) { sx += x; nx++; }
        if (y >= 0) { sy += y; ny++; }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (nx) s_cx = (int)(sx / nx);
    if (ny) s_cy = (int)(sy / ny);
    ESP_LOGI(TAG, "stick centre x=%d y=%d", s_cx, s_cy);
}

static void joy_task(void *arg)
{
    (void)arg;
    TickType_t t = xTaskGetTickCount();
    float acc_x = 0, acc_y = 0, acc_w = 0, acc_p = 0;
    bool pressed[JOY_BUTTONS] = {0};
    uint8_t cnt[JOY_BUTTONS] = {0};
    bool was_active = false;

    for (;;) {
        vTaskDelayUntil(&t, pdMS_TO_TICKS(10));

        joy_cfg_t c;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        c = s_cfg;
        bool cal = s_need_cal;
        s_need_cal = false;
        xSemaphoreGive(s_lock);

        bool any_pin = false;
        for (int i = 0; i < JOY_PINS; i++) if (c.pin[i] >= 0) any_pin = true;
        bool active = c.en && any_pin;

        if (!active) {
            if (was_active) {
                hid_buttons(0);
                hid_flush();
                for (int i = 0; i < JOY_BUTTONS; i++) { pressed[i] = false; cnt[i] = 0; }
            }
            was_active = false;
            continue;
        }
        was_active = true;

        if (cal) calibrate(&c);

        // ---- buttons (debounced 20 ms) ----
        uint8_t mask = 0;
        float mult = 1.0f;
        float scroll = 0.0f;
        for (int i = 0; i < JOY_BUTTONS; i++) {
            int pin = c.pin[2 + i];
            if (pin < 0) { pressed[i] = false; continue; }
            bool raw = (gpio_get_level((gpio_num_t)pin) == (c.bl ? 1 : 0));
            if (raw != pressed[i]) {
                if (++cnt[i] >= 2) {
                    pressed[i] = raw;
                    cnt[i] = 0;
                    if (raw) {                       // press edge
                        act_t a = parse_action(c.act[i]);
                        if (a == A_RECENTER) {
                            calibrate(&c);
                        } else if (a == A_CMD) {
                            cmd_post(c.act[i] + 4, NULL, NULL);
                        }
                    }
                }
            } else {
                cnt[i] = 0;
            }
            if (!pressed[i]) continue;
            switch (parse_action(c.act[i])) {
                case A_LEFT: mask |= HID_BTN_LEFT; break;
                case A_RIGHT: mask |= HID_BTN_RIGHT; break;
                case A_MIDDLE: mask |= HID_BTN_MIDDLE; break;
                case A_BACK: mask |= HID_BTN_BACK; break;
                case A_FWD: mask |= HID_BTN_FWD; break;
                case A_SCROLL_UP: scroll += 0.12f; break;
                case A_SCROLL_DN: scroll -= 0.12f; break;
                case A_SLOW: mult *= 0.25f; break;
                case A_FAST: mult *= 2.5f; break;
                default: break;
            }
        }

        // ---- axes ----
        float rx = 0, ry = 0;
        if (c.pin[0] >= 0) rx = norm_axis(read_axis(c.pin[0]), s_cx);
        if (c.pin[1] >= 0) ry = norm_axis(read_axis(c.pin[1]), s_cy);
        if (c.swap) { float tmp = rx; rx = ry; ry = tmp; }
        float dz = c.dz / 100.0f;
        float vx = shape(rx, dz, c.invx);
        float vy = shape(ry, dz, c.invy);

        float mdx = 0, mdy = 0, mw = 0, mp = 0;
        float speed = (float)c.spd * mult;
        for (int a = 0; a < 2; a++) {
            float v = a == 0 ? vx : vy;
            int tid;
            axis_t tg = parse_axis(a == 0 ? c.ax : c.ay, &tid);
            switch (tg) {
                case T_MOUSE_X: mdx += v * speed; break;
                case T_MOUSE_Y: mdy += v * speed; break;
                case T_WHEEL_V: mw += -v * (float)c.spd * 0.015f; break;    // push up = scroll up
                case T_WHEEL_H: mp += v * (float)c.spd * 0.015f; break;
                case T_SERVO: servo_axis(tid, v); break;
                case T_MOTOR: motor_axis(tid, v); break;
                default: break;
            }
        }
        acc_x += mdx;
        acc_y += mdy;
        acc_w += mw + scroll;
        acc_p += mp;
        int ix = (int)acc_x, iy = (int)acc_y, iw = (int)acc_w, ip = (int)acc_p;
        acc_x -= ix; acc_y -= iy; acc_w -= iw; acc_p -= ip;

        hid_buttons(mask);
        hid_move(ix, iy, iw, ip);
        hid_flush();
    }
}

// ---- configuration API ------------------------------------------------------------------
void joy_init(void)
{
    s_lock = xSemaphoreCreateMutex();

    adc_oneshot_unit_init_cfg_t ucfg;
    memset(&ucfg, 0, sizeof(ucfg));
    ucfg.unit_id = ADC_UNIT_1;
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&ucfg, &s_adc));

    joy_cfg_t tmp;
    size_t len = sizeof(tmp);
    if (store_get_blob("joy", &tmp, &len) && len == sizeof(tmp) && tmp.magic == BLOB_MAGIC) {
        s_cfg = tmp;
    } else {
        defaults();
    }
    // sanitize persisted data
    s_cfg.ax[AX_LEN - 1] = 0;
    s_cfg.ay[AX_LEN - 1] = 0;
    for (int i = 0; i < JOY_BUTTONS; i++) s_cfg.act[i][ACT_LEN - 1] = 0;
    if (!valid_axis(s_cfg.ax)) strlcpy(s_cfg.ax, "mouse_x", AX_LEN);
    if (!valid_axis(s_cfg.ay)) strlcpy(s_cfg.ay, "mouse_y", AX_LEN);
    for (int i = 0; i < JOY_BUTTONS; i++) {
        if (!valid_action(s_cfg.act[i])) strlcpy(s_cfg.act[i], "none", ACT_LEN);
    }
    if (s_cfg.dz > 60) s_cfg.dz = 12;
    if (s_cfg.spd < 1 || s_cfg.spd > 30) s_cfg.spd = 8;
    if (s_cfg.out > HID_OUT_BOTH) s_cfg.out = HID_OUT_BOTH;

    for (int i = 0; i < JOY_PINS; i++) {
        int pin = s_cfg.pin[i];
        if (pin < 0) { s_cfg.pin[i] = -1; continue; }
        char err[80];
        if (!gpiomap_can_use(pin, GPM_OWNER_JOY, i, i < 2, err, sizeof(err))) {
            ESP_LOGW(TAG, "joystick %s unmapped at boot: %s", ROLE_NAMES[i], err);
            s_cfg.pin[i] = -1;
        } else {
            gpiomap_claim(pin, GPM_OWNER_JOY, i, ROLE_NAMES[i]);
        }
    }
    setup_hw_locked();
    xTaskCreate(joy_task, "joystick", 4096, NULL, 6, NULL);
}

bool joy_set_pins(const int pins[JOY_PINS], char *err, size_t err_sz)
{
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int8_t old[JOY_PINS];
    memcpy(old, s_cfg.pin, sizeof(old));
    gpiomap_release_kind(GPM_OWNER_JOY);

    bool valid = true;
    for (int i = 0; i < JOY_PINS && valid; i++) {
        int p = pins[i];
        if (p < 0) continue;
        if (!gpiomap_can_use(p, GPM_OWNER_JOY, i, i < 2, err, err_sz)) { valid = false; break; }
        for (int j = 0; j < i; j++) {
            if (pins[j] == p) {
                snprintf(err, err_sz, "GPIO %d assigned twice (%s and %s)", p, ROLE_NAMES[j], ROLE_NAMES[i]);
                valid = false;
                break;
            }
        }
    }

    if (!valid) {
        for (int i = 0; i < JOY_PINS; i++) {
            if (old[i] >= 0) gpiomap_claim(old[i], GPM_OWNER_JOY, i, ROLE_NAMES[i]);
        }
    } else {
        for (int i = 0; i < JOY_PINS; i++) {
            bool still_used = false;
            for (int j = 0; j < JOY_PINS; j++) if (old[i] >= 0 && pins[j] == old[i]) still_used = true;
            if (old[i] >= 0 && !still_used) gpio_reset_pin((gpio_num_t)old[i]);
            s_cfg.pin[i] = (int8_t)(pins[i] < 0 ? -1 : pins[i]);
            if (pins[i] >= 0) gpiomap_claim(pins[i], GPM_OWNER_JOY, i, ROLE_NAMES[i]);
        }
        setup_hw_locked();
        store_request_save();
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool joy_set_opt(const char *key, int val, char *err, size_t err_sz)
{
    bool ok = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!strcmp(key, "en")) s_cfg.en = val ? 1 : 0;
    else if (!strcmp(key, "invx")) s_cfg.invx = val ? 1 : 0;
    else if (!strcmp(key, "invy")) s_cfg.invy = val ? 1 : 0;
    else if (!strcmp(key, "swap")) s_cfg.swap = val ? 1 : 0;
    else if (!strcmp(key, "bl")) { s_cfg.bl = val ? 1 : 0; setup_hw_locked(); }
    else if (!strcmp(key, "dz")) s_cfg.dz = (uint8_t)(val < 0 ? 0 : (val > 60 ? 60 : val));
    else if (!strcmp(key, "spd")) s_cfg.spd = (uint8_t)(val < 1 ? 1 : (val > 30 ? 30 : val));
    else if (!strcmp(key, "out")) {
        s_cfg.out = (uint8_t)(val < 0 ? 0 : (val > 2 ? 2 : val));
        hid_set_output(s_cfg.out);
    } else {
        snprintf(err, err_sz, "unknown joycfg key '%s'", key);
        ok = false;
    }
    if (ok) store_request_save();
    xSemaphoreGive(s_lock);
    return ok;
}

bool joy_set_axis(char axis, const char *target, char *err, size_t err_sz)
{
    if (!valid_axis(target)) {
        snprintf(err, err_sz, "bad axis target '%s'", target);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(axis == 'y' ? s_cfg.ay : s_cfg.ax, target, AX_LEN);
    store_request_save();
    xSemaphoreGive(s_lock);
    return true;
}

bool joy_set_action(int button, const char *action, char *err, size_t err_sz)
{
    if (button < 0 || button >= JOY_BUTTONS) {
        snprintf(err, err_sz, "bad button");
        return false;
    }
    if (!valid_action(action)) {
        snprintf(err, err_sz, "bad action '%s'", action);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_cfg.act[button], action, ACT_LEN);
    store_request_save();
    xSemaphoreGive(s_lock);
    return true;
}

void joy_recenter(void)
{
    s_need_cal = true;
}

bool joy_active(void)
{
    bool any = false;
    for (int i = 0; i < JOY_PINS; i++) if (s_cfg.pin[i] >= 0) any = true;
    return s_cfg.en && any;
}

void joy_dump_pins(joy_emit_fn emit, void *ctx)
{
    char line[96];
    snprintf(line, sizeof(line), "HWPINS:joy=%d,%d,%d,%d,%d,%d,%d", s_cfg.pin[0], s_cfg.pin[1], s_cfg.pin[2],
             s_cfg.pin[3], s_cfg.pin[4], s_cfg.pin[5], s_cfg.pin[6]);
    emit(ctx, line);
}

void joy_dump(joy_emit_fn emit, void *ctx)
{
    char line[128];
    joy_cfg_t c;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c = s_cfg;
    xSemaphoreGive(s_lock);
    snprintf(line, sizeof(line), "JOYCFG:en=%d,invx=%d,invy=%d,swap=%d,dz=%d,spd=%d,bl=%d,out=%d,ax=%s,ay=%s",
             c.en, c.invx, c.invy, c.swap, c.dz, c.spd, c.bl, c.out, c.ax, c.ay);
    emit(ctx, line);
    for (int i = 0; i < JOY_BUTTONS; i++) {
        snprintf(line, sizeof(line), "JOYACT:%s=%s", ROLE_NAMES[2 + i], c.act[i]);
        emit(ctx, line);
    }
    emit(ctx, "JOYDONE");
}

void joy_save(void)
{
    joy_cfg_t c;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c = s_cfg;
    xSemaphoreGive(s_lock);
    store_set_blob("joy", &c, sizeof(c));
}