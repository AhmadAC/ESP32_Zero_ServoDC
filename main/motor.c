#include "motor.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"

#include "gpio_map.h"
#include "store.h"

static const char *TAG = "MOTOR";

#define MOTOR_LEDC_TIMER LEDC_TIMER_1
#define MOTOR_LEDC_MODE LEDC_LOW_SPEED_MODE
#define MOTOR_LEDC_RES LEDC_TIMER_10_BIT
#define MOTOR_LEDC_MAX_DUTY ((1u << 10) - 1u)
#define MOTOR_LEDC_FREQ 20000
#define BLOB_MAGIC 0x4D545231u   // "MTR1"

typedef struct {
    uint8_t active;
    uint8_t mode;
    int8_t in1;
    int8_t in2;
    int8_t pwm;
    uint8_t inv;
    char name[MOTOR_NAME_LEN];
} motor_cfg_t;

typedef struct {
    uint32_t magic;
    motor_cfg_t mtr[MOTOR_MAX];
} motor_blob_t;

static motor_cfg_t s_mtr[MOTOR_MAX];
static int16_t s_speed[MOTOR_MAX];
static int8_t s_ch_a[MOTOR_MAX];
static int8_t s_ch_b[MOTOR_MAX];
static SemaphoreHandle_t s_lock;

static inline void LOCK(void) { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static inline void UNLOCK(void) { xSemaphoreGiveRecursive(s_lock); }

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static const char *mode_to_str(uint8_t mode)
{
    if (mode == MOTOR_MODE_2PIN_INV) return "2pin_inv";
    if (mode == MOTOR_MODE_3PIN) return "3pin";
    if (mode == MOTOR_MODE_DIRPWM) return "dirpwm";
    return "2pin";
}

static bool parse_mode(const char *s, uint8_t *out)
{
    if (!s) return false;
    if (!strcmp(s, "2pin")) { *out = MOTOR_MODE_2PIN; return true; }
    if (!strcmp(s, "2pin_inv") || !strcmp(s, "2pin_low")) { *out = MOTOR_MODE_2PIN_INV; return true; }
    if (!strcmp(s, "3pin")) { *out = MOTOR_MODE_3PIN; return true; }
    if (!strcmp(s, "dirpwm")) { *out = MOTOR_MODE_DIRPWM; return true; }
    return false;
}

static void sanitize_name(char *dst, const char *src, int id)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j < MOTOR_NAME_LEN - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c > 0x7E) continue;
        dst[j++] = (c == ',') ? ' ' : (char)c;
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = 0;
    if (j == 0) {
        snprintf(dst, MOTOR_NAME_LEN, "Motor_%d", id + 1);
    }
}

static void label_for(int id, char *out, size_t n)
{
    snprintf(out, n, "motor %d", id);
}

static void setup_digital_out(int pin)
{
    if (pin < 0) return;
    gpio_config_t io;
    memset(&io, 0, sizeof(io));
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
    gpio_set_level((gpio_num_t)pin, 0);
}

static bool setup_pwm_out(int pin, int ch)
{
    if (pin < 0 || ch < 0) return false;
    ledc_channel_config_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.gpio_num = pin;
    cc.speed_mode = MOTOR_LEDC_MODE;
    cc.channel = (ledc_channel_t)ch;
    cc.intr_type = LEDC_INTR_DISABLE;
    cc.timer_sel = MOTOR_LEDC_TIMER;
    cc.duty = 0;
    cc.hpoint = 0;
    return ledc_channel_config(&cc) == ESP_OK;
}

static void set_pwm_duty(int ch, uint32_t duty)
{
    if (ch < 0) return;
    if (duty > MOTOR_LEDC_MAX_DUTY) duty = MOTOR_LEDC_MAX_DUTY;
    ledc_set_duty(MOTOR_LEDC_MODE, (ledc_channel_t)ch, duty);
    ledc_update_duty(MOTOR_LEDC_MODE, (ledc_channel_t)ch);
}

static void write_motor(int id)
{
    const motor_cfg_t *m = &s_mtr[id];
    if (!m->active) return;

    bool is_inv_dir = (m->inv & 1) != 0;
    bool is_active_low = (m->mode == MOTOR_MODE_2PIN_INV) || ((m->inv & 2) != 0);

    int spd = clampi(s_speed[id], -100, 100);
    if (is_inv_dir) spd = -spd;
    uint32_t duty = (uint32_t)((abs(spd) * (int)MOTOR_LEDC_MAX_DUTY) / 100);

    if (m->mode == MOTOR_MODE_2PIN || m->mode == MOTOR_MODE_2PIN_INV) {
        if (is_active_low) {
            // Active-LOW PWM: 100% duty (HIGH / 3.3V) is inactive/off, 0% duty (LOW / 0V) is full-on
            uint32_t active_duty = MOTOR_LEDC_MAX_DUTY - duty;
            if (spd > 0) {
                set_pwm_duty(s_ch_a[id], active_duty);
                set_pwm_duty(s_ch_b[id], MOTOR_LEDC_MAX_DUTY);
            } else if (spd < 0) {
                set_pwm_duty(s_ch_a[id], MOTOR_LEDC_MAX_DUTY);
                set_pwm_duty(s_ch_b[id], active_duty);
            } else {
                set_pwm_duty(s_ch_a[id], MOTOR_LEDC_MAX_DUTY);
                set_pwm_duty(s_ch_b[id], MOTOR_LEDC_MAX_DUTY);
            }
        } else {
            // Standard Active-HIGH PWM: 0% duty (LOW / 0V) is off, 100% duty (HIGH / 3.3V) is full-on
            if (spd > 0) {
                set_pwm_duty(s_ch_a[id], duty);
                set_pwm_duty(s_ch_b[id], 0);
            } else if (spd < 0) {
                set_pwm_duty(s_ch_a[id], 0);
                set_pwm_duty(s_ch_b[id], duty);
            } else {
                set_pwm_duty(s_ch_a[id], 0);
                set_pwm_duty(s_ch_b[id], 0);
            }
        }
    } else if (m->mode == MOTOR_MODE_3PIN) {
        if (spd > 0) {
            gpio_set_level((gpio_num_t)m->in1, is_active_low ? 0 : 1);
            gpio_set_level((gpio_num_t)m->in2, is_active_low ? 1 : 0);
            set_pwm_duty(s_ch_a[id], is_active_low ? (MOTOR_LEDC_MAX_DUTY - duty) : duty);
        } else if (spd < 0) {
            gpio_set_level((gpio_num_t)m->in1, is_active_low ? 1 : 0);
            gpio_set_level((gpio_num_t)m->in2, is_active_low ? 0 : 1);
            set_pwm_duty(s_ch_a[id], is_active_low ? (MOTOR_LEDC_MAX_DUTY - duty) : duty);
        } else {
            gpio_set_level((gpio_num_t)m->in1, is_active_low ? 1 : 0);
            gpio_set_level((gpio_num_t)m->in2, is_active_low ? 1 : 0);
            set_pwm_duty(s_ch_a[id], is_active_low ? MOTOR_LEDC_MAX_DUTY : 0);
        }
    } else { // MOTOR_MODE_DIRPWM
        if (is_active_low) {
            uint32_t active_duty = MOTOR_LEDC_MAX_DUTY - duty;
            if (spd > 0) {
                gpio_set_level((gpio_num_t)m->in1, 0);
                set_pwm_duty(s_ch_a[id], active_duty);
            } else if (spd < 0) {
                gpio_set_level((gpio_num_t)m->in1, 1);
                set_pwm_duty(s_ch_a[id], active_duty);
            } else {
                gpio_set_level((gpio_num_t)m->in1, 0);
                set_pwm_duty(s_ch_a[id], MOTOR_LEDC_MAX_DUTY);
            }
        } else {
            if (spd > 0) {
                gpio_set_level((gpio_num_t)m->in1, 0);
                set_pwm_duty(s_ch_a[id], duty);
            } else if (spd < 0) {
                gpio_set_level((gpio_num_t)m->in1, 1);
                set_pwm_duty(s_ch_a[id], duty);
            } else {
                gpio_set_level((gpio_num_t)m->in1, 0);
                set_pwm_duty(s_ch_a[id], 0);
            }
        }
    }
}

static bool validate_pins(int id, uint8_t mode, int in1, int in2, int pwm,
                          int *out_in2, int *out_pwm, char *err, size_t err_sz)
{
    int u_in2 = in2;
    int u_pwm = pwm;
    if (mode == MOTOR_MODE_2PIN || mode == MOTOR_MODE_2PIN_INV) {
        u_pwm = -1;
        if (in1 < 0 || u_in2 < 0) {
            snprintf(err, err_sz, "2-pin mode needs both IN1 and IN2 GPIOs");
            return false;
        }
        if (in1 == u_in2) {
            snprintf(err, err_sz, "IN1 and IN2 cannot use the same GPIO");
            return false;
        }
    } else if (mode == MOTOR_MODE_3PIN) {
        if (in1 < 0 || u_in2 < 0 || u_pwm < 0) {
            snprintf(err, err_sz, "3-pin mode needs IN1, IN2, and PWM GPIOs");
            return false;
        }
        if (in1 == u_in2 || in1 == u_pwm || u_in2 == u_pwm) {
            snprintf(err, err_sz, "IN1, IN2, and PWM must use different GPIOs");
            return false;
        }
    } else { // MOTOR_MODE_DIRPWM
        u_in2 = -1;
        if (in1 < 0 || u_pwm < 0) {
            snprintf(err, err_sz, "DIR+PWM mode needs DIR (IN1) and PWM GPIOs");
            return false;
        }
        if (in1 == u_pwm) {
            snprintf(err, err_sz, "DIR and PWM cannot use the same GPIO");
            return false;
        }
    }

    if (!gpiomap_can_use(in1, GPM_OWNER_MOTOR, id, false, err, err_sz)) return false;
    if (u_in2 >= 0 && !gpiomap_can_use(u_in2, GPM_OWNER_MOTOR, id, false, err, err_sz)) return false;
    if (u_pwm >= 0 && !gpiomap_can_use(u_pwm, GPM_OWNER_MOTOR, id, false, err, err_sz)) return false;

    *out_in2 = u_in2;
    *out_pwm = u_pwm;
    return true;
}

static bool attach_motor(int id, char *err, size_t err_sz)
{
    const motor_cfg_t *m = &s_mtr[id];
    s_ch_a[id] = -1;
    s_ch_b[id] = -1;

    int ch_a = gpiomap_alloc_ledc();
    if (ch_a < 0) {
        if (err) snprintf(err, err_sz, "all 8 PWM channels are in use");
        return false;
    }
    s_ch_a[id] = (int8_t)ch_a;

    if (m->mode == MOTOR_MODE_2PIN || m->mode == MOTOR_MODE_2PIN_INV) {
        int ch_b = gpiomap_alloc_ledc();
        if (ch_b < 0) {
            gpiomap_free_ledc(ch_a);
            s_ch_a[id] = -1;
            if (err) snprintf(err, err_sz, "all 8 PWM channels are in use");
            return false;
        }
        s_ch_b[id] = (int8_t)ch_b;

        if (!setup_pwm_out(m->in1, ch_a) || !setup_pwm_out(m->in2, ch_b)) {
            gpiomap_free_ledc(ch_a);
            gpiomap_free_ledc(ch_b);
            s_ch_a[id] = -1;
            s_ch_b[id] = -1;
            if (err) snprintf(err, err_sz, "could not start PWM for motor %d", id);
            return false;
        }
    } else if (m->mode == MOTOR_MODE_3PIN) {
        setup_digital_out(m->in1);
        setup_digital_out(m->in2);
        if (!setup_pwm_out(m->pwm, ch_a)) {
            gpiomap_free_ledc(ch_a);
            s_ch_a[id] = -1;
            if (err) snprintf(err, err_sz, "could not start PWM on GPIO %d", m->pwm);
            return false;
        }
    } else { // MOTOR_MODE_DIRPWM
        setup_digital_out(m->in1);
        if (!setup_pwm_out(m->pwm, ch_a)) {
            gpiomap_free_ledc(ch_a);
            s_ch_a[id] = -1;
            if (err) snprintf(err, err_sz, "could not start PWM on GPIO %d", m->pwm);
            return false;
        }
    }

    char lab[14];
    label_for(id, lab, sizeof(lab));
    gpiomap_claim(m->in1, GPM_OWNER_MOTOR, id, lab);
    if (m->in2 >= 0) gpiomap_claim(m->in2, GPM_OWNER_MOTOR, id, lab);
    if (m->pwm >= 0) gpiomap_claim(m->pwm, GPM_OWNER_MOTOR, id, lab);

    s_speed[id] = 0;
    write_motor(id);
    return true;
}

static void detach_motor(int id)
{
    const motor_cfg_t *m = &s_mtr[id];
    if (s_ch_a[id] >= 0) {
        ledc_stop(MOTOR_LEDC_MODE, (ledc_channel_t)s_ch_a[id], 0);
        gpiomap_free_ledc(s_ch_a[id]);
        s_ch_a[id] = -1;
    }
    if (s_ch_b[id] >= 0) {
        ledc_stop(MOTOR_LEDC_MODE, (ledc_channel_t)s_ch_b[id], 0);
        gpiomap_free_ledc(s_ch_b[id]);
        s_ch_b[id] = -1;
    }
    if (m->in1 >= 0) gpio_reset_pin((gpio_num_t)m->in1);
    if (m->in2 >= 0) gpio_reset_pin((gpio_num_t)m->in2);
    if (m->pwm >= 0) gpio_reset_pin((gpio_num_t)m->pwm);
    gpiomap_release_owner(GPM_OWNER_MOTOR, id);
    s_speed[id] = 0;
}

static void load(void)
{
    memset(s_mtr, 0, sizeof(s_mtr));
    for (int i = 0; i < MOTOR_MAX; i++) {
        s_mtr[i].in1 = -1;
        s_mtr[i].in2 = -1;
        s_mtr[i].pwm = -1;
        s_speed[i] = 0;
        s_ch_a[i] = -1;
        s_ch_b[i] = -1;
    }

    motor_blob_t b;
    size_t len = sizeof(b);
    if (!store_get_blob("motors", &b, &len) || len != sizeof(b) || b.magic != BLOB_MAGIC) {
        return;
    }
    memcpy(s_mtr, b.mtr, sizeof(s_mtr));

    for (int i = 0; i < MOTOR_MAX; i++) {
        motor_cfg_t *m = &s_mtr[i];
        m->name[MOTOR_NAME_LEN - 1] = 0;
        if (!m->active) continue;
        if (m->mode > MOTOR_MODE_2PIN_INV) m->mode = MOTOR_MODE_2PIN;
        sanitize_name(m->name, m->name, i);

        char err[96];
        int u_in2 = -1, u_pwm = -1;
        if (!validate_pins(i, m->mode, m->in1, m->in2, m->pwm, &u_in2, &u_pwm, err, sizeof(err))) {
            ESP_LOGW(TAG, "motor %d disabled at boot: %s", i, err);
            m->active = 0;
            continue;
        }
        m->in2 = (int8_t)u_in2;
        m->pwm = (int8_t)u_pwm;
        if (!attach_motor(i, err, sizeof(err))) {
            ESP_LOGW(TAG, "motor %d attach failed at boot: %s", i, err);
            m->active = 0;
        }
    }
}

void motor_init(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();

    ledc_timer_config_t t;
    memset(&t, 0, sizeof(t));
    t.speed_mode = MOTOR_LEDC_MODE;
    t.duty_resolution = MOTOR_LEDC_RES;
    t.timer_num = MOTOR_LEDC_TIMER;
    t.freq_hz = MOTOR_LEDC_FREQ;
    t.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&t));

    LOCK();
    load();
    UNLOCK();
    ESP_LOGI(TAG, "DC motor driver ready (20 kHz PWM)");
}

bool motor_add(const char *mode_str, int in1, int in2, int pwm, int inv, const char *name,
               int *out_id, char *err, size_t err_sz)
{
    uint8_t mode = MOTOR_MODE_2PIN;
    if (!parse_mode(mode_str, &mode)) {
        snprintf(err, err_sz, "unknown motor mode '%s' (use 2pin, 2pin_inv, 3pin, or dirpwm)", mode_str ? mode_str : "");
        return false;
    }

    bool ok = false;
    LOCK();
    int id = -1;
    for (int i = 0; i < MOTOR_MAX; i++) {
        if (!s_mtr[i].active) { id = i; break; }
    }
    int u_in2 = -1, u_pwm = -1;
    if (id < 0) {
        snprintf(err, err_sz, "maximum of %d motors reached", MOTOR_MAX);
    } else if (validate_pins(id, mode, in1, in2, pwm, &u_in2, &u_pwm, err, err_sz)) {
        motor_cfg_t *m = &s_mtr[id];
        memset(m, 0, sizeof(*m));
        m->active = 1;
        m->mode = mode;
        m->in1 = (int8_t)in1;
        m->in2 = (int8_t)u_in2;
        m->pwm = (int8_t)u_pwm;
        m->inv = (uint8_t)inv;
        sanitize_name(m->name, name, id);
        if (attach_motor(id, err, err_sz)) {
            if (out_id) *out_id = id;
            ok = true;
            store_request_save();
        } else {
            m->active = 0;
        }
    }
    UNLOCK();
    return ok;
}

bool motor_cfg(int id, const char *mode_str, int in1, int in2, int pwm, int inv, const char *name,
               char *err, size_t err_sz)
{
    uint8_t mode = MOTOR_MODE_2PIN;
    if (!parse_mode(mode_str, &mode)) {
        snprintf(err, err_sz, "unknown motor mode '%s'", mode_str ? mode_str : "");
        return false;
    }

    bool ok = false;
    LOCK();
    int u_in2 = -1, u_pwm = -1;
    if (id < 0 || id >= MOTOR_MAX || !s_mtr[id].active) {
        snprintf(err, err_sz, "motor %d does not exist", id);
    } else if (validate_pins(id, mode, in1, in2, pwm, &u_in2, &u_pwm, err, err_sz)) {
        motor_cfg_t old_cfg = s_mtr[id];
        int16_t prev_speed = s_speed[id];

        detach_motor(id);
        s_mtr[id].active = 1;
        s_mtr[id].mode = mode;
        s_mtr[id].in1 = (int8_t)in1;
        s_mtr[id].in2 = (int8_t)u_in2;
        s_mtr[id].pwm = (int8_t)u_pwm;
        s_mtr[id].inv = (uint8_t)inv;
        sanitize_name(s_mtr[id].name, name, id);

        if (attach_motor(id, err, err_sz)) {
            s_speed[id] = clampi(prev_speed, -100, 100);
            write_motor(id);
            store_request_save();
            ok = true;
        } else {
            s_mtr[id] = old_cfg;
            char dummy[64];
            attach_motor(id, dummy, sizeof(dummy));
        }
    }
    UNLOCK();
    return ok;
}

bool motor_rename(int id, const char *name, char *err, size_t err_sz)
{
    bool ok = false;
    LOCK();
    if (id < 0 || id >= MOTOR_MAX || !s_mtr[id].active) {
        snprintf(err, err_sz, "motor %d does not exist", id);
    } else if (!name || !name[0]) {
        snprintf(err, err_sz, "motor name cannot be empty");
    } else {
        sanitize_name(s_mtr[id].name, name, id);
        store_request_save();
        ok = true;
    }
    UNLOCK();
    return ok;
}

bool motor_del(int id, char *err, size_t err_sz)
{
    bool ok = false;
    LOCK();
    if (id < 0 || id >= MOTOR_MAX || !s_mtr[id].active) {
        snprintf(err, err_sz, "motor %d does not exist", id);
    } else {
        detach_motor(id);
        memset(&s_mtr[id], 0, sizeof(s_mtr[id]));
        s_mtr[id].in1 = -1;
        s_mtr[id].in2 = -1;
        s_mtr[id].pwm = -1;
        store_request_save();
        ok = true;
    }
    UNLOCK();
    return ok;
}

int motor_first_active(void)
{
    int found = -1;
    LOCK();
    for (int i = 0; i < MOTOR_MAX; i++) {
        if (s_mtr[i].active) { found = i; break; }
    }
    UNLOCK();
    return found;
}

bool motor_set_speed(int id, int speed)
{
    bool ok = false;
    LOCK();
    if (id >= 0 && id < MOTOR_MAX && s_mtr[id].active) {
        s_speed[id] = (int16_t)clampi(speed, -100, 100);
        write_motor(id);
        ok = true;
    }
    UNLOCK();
    return ok;
}

void motor_stop_all(void)
{
    LOCK();
    for (int i = 0; i < MOTOR_MAX; i++) {
        if (s_mtr[i].active) {
            s_speed[i] = 0;
            write_motor(i);
        }
    }
    UNLOCK();
}

void motor_axis(int id, float v)
{
    LOCK();
    if (id >= 0 && id < MOTOR_MAX && s_mtr[id].active) {
        int spd = clampi((int)lroundf(v * 100.0f), -100, 100);
        if (spd != s_speed[id]) {
            s_speed[id] = (int16_t)spd;
            write_motor(id);
        }
    }
    UNLOCK();
}

void motor_dump(motor_emit_fn emit, void *ctx)
{
    char line[112];
    LOCK();
    for (int i = 0; i < MOTOR_MAX; i++) {
        const motor_cfg_t *m = &s_mtr[i];
        if (m->active) {
            snprintf(line, sizeof(line), "MTR:%d,1,%s,%d,%d,%d,%d,%d,%s",
                     i, mode_to_str(m->mode), m->in1, m->in2, m->pwm, m->inv, s_speed[i], m->name);
        } else {
            snprintf(line, sizeof(line), "MTR:%d,0,2pin,-1,-1,-1,0,0,", i);
        }
        emit(ctx, line);
    }
    UNLOCK();
    emit(ctx, "MTRDONE");
}

void motor_save(void)
{
    motor_blob_t b;
    memset(&b, 0, sizeof(b));
    LOCK();
    b.magic = BLOB_MAGIC;
    memcpy(b.mtr, s_mtr, sizeof(s_mtr));
    UNLOCK();
    store_set_blob("motors", &b, sizeof(b));
}