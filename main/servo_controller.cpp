

// main/servo_controller.cpp
#include "servo_controller.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "SERVO";

#define LEDC_TIMER          LEDC_TIMER_0
#define LEDC_MODE           LEDC_LOW_SPEED_MODE
#define LEDC_DUTY_RES       LEDC_TIMER_14_BIT
#define LEDC_FREQUENCY      50
#define SERVO_NVS_MAGIC     0x53525632

typedef struct {
    uint32_t magic;
    servo_slot_t slots[SERVO_MAX_SLOTS];
} servo_nvs_store_t;

static servo_slot_t s_slots[SERVO_MAX_SLOTS];
static SemaphoreHandle_t s_servo_mutex = NULL;

static void lock_servo(void) {
    if (s_servo_mutex) xSemaphoreTakeRecursive(s_servo_mutex, portMAX_DELAY);
}

static void unlock_servo(void) {
    if (s_servo_mutex) xSemaphoreGiveRecursive(s_servo_mutex);
}

bool servo_is_valid_gpio(int gpio) {
    if (gpio < 0 || gpio > 48) return false;
    // Protect USB-Serial-JTAG (19, 20) and SPI Flash/PSRAM pins (22..32)
    if (gpio == 19 || gpio == 20) return false;
    if (gpio >= 22 && gpio <= 32) return false;
    return true;
}

static bool is_gpio_used_by_other_servo(int gpio, int exclude_id) {
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (i != exclude_id && s_slots[i].active && s_slots[i].gpio == gpio) {
            return true;
        }
    }
    return false;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t slot_to_duty(const servo_slot_t *slot) {
    int min_a = clamp_int(slot->min_angle, 0, 180);
    int max_a = clamp_int(slot->max_angle, min_a, 180);
    int logical = clamp_int(slot->angle, min_a, max_a);
    int trim = clamp_int(slot->trim, -45, 45);

    int base = slot->inverted ? (max_a - (logical - min_a)) : logical;
    int phys = clamp_int(base + trim, 0, 180);

    uint32_t pulse_us = SERVO_MIN_US + ((SERVO_MAX_US - SERVO_MIN_US) * (uint32_t)phys) / 180U;
    uint32_t duty = (pulse_us * ((1U << 14) - 1U)) / 20000U;
    return duty;
}

static void apply_slot_pwm(int id) {
    if (id < 0 || id >= SERVO_MAX_SLOTS || !s_slots[id].active) return;
    uint32_t duty = slot_to_duty(&s_slots[id]);
    ledc_set_duty(LEDC_MODE, (ledc_channel_t)id, duty);
    ledc_update_duty(LEDC_MODE, (ledc_channel_t)id);
}

static void attach_slot_channel(int id) {
    if (id < 0 || id >= SERVO_MAX_SLOTS || !s_slots[id].active) return;
    if (!servo_is_valid_gpio(s_slots[id].gpio)) return;

    gpio_reset_pin((gpio_num_t)s_slots[id].gpio);

    ledc_channel_config_t ledc_channel = {};
    ledc_channel.gpio_num   = s_slots[id].gpio;
    ledc_channel.speed_mode = LEDC_MODE;
    ledc_channel.channel    = (ledc_channel_t)id;
    ledc_channel.intr_type  = LEDC_INTR_DISABLE;
    ledc_channel.timer_sel  = LEDC_TIMER;
    ledc_channel.duty       = slot_to_duty(&s_slots[id]);
    ledc_channel.hpoint     = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
}

static void detach_slot_channel(int id, int old_gpio) {
    if (id < 0 || id >= SERVO_MAX_SLOTS) return;
    ledc_stop(LEDC_MODE, (ledc_channel_t)id, 0);
    if (servo_is_valid_gpio(old_gpio)) {
        gpio_reset_pin((gpio_num_t)old_gpio);
    }
}

static void init_default_slots(void) {
    memset(s_slots, 0, sizeof(s_slots));
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        s_slots[i].id = i;
        s_slots[i].gpio = -1;
        s_slots[i].min_angle = SERVO_MIN_ANGLE;
        s_slots[i].max_angle = SERVO_MAX_ANGLE;
    }

    s_slots[0].active = true;
    s_slots[0].id = 0;
    s_slots[0].gpio = (int)SERVO_PIN;
    s_slots[0].side = SERVO_SIDE_CENTER;
    s_slots[0].angle = SERVO_MIN_ANGLE;
    s_slots[0].trim = 0;
    s_slots[0].min_angle = SERVO_MIN_ANGLE;
    s_slots[0].max_angle = SERVO_MAX_ANGLE;
    s_slots[0].inverted = false;
    snprintf(s_slots[0].name, SERVO_NAME_MAX_LEN, "MainClaw");
}

bool servo_save_nvs(void) {
    lock_servo();
    servo_nvs_store_t store;
    memset(&store, 0, sizeof(store));
    store.magic = SERVO_NVS_MAGIC;
    memcpy(store.slots, s_slots, sizeof(s_slots));

    bool ok = false;
    nvs_handle_t handle;
    if (nvs_open("servos_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        if (nvs_set_blob(handle, "store", &store, sizeof(store)) == ESP_OK) {
            if (nvs_commit(handle) == ESP_OK) {
                ok = true;
            }
        }
        nvs_close(handle);
    }
    unlock_servo();
    if (ok) {
        ESP_LOGI(TAG, "Servo configurations and trims saved to NVS.");
    }
    return ok;
}

static void load_servos_nvs(void) {
    init_default_slots();

    nvs_handle_t handle;
    if (nvs_open("servos_cfg", NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    servo_nvs_store_t store;
    size_t required = sizeof(store);
    esp_err_t err = nvs_get_blob(handle, "store", &store, &required);
    nvs_close(handle);

    if (err == ESP_OK && required == sizeof(store) && store.magic == SERVO_NVS_MAGIC) {
        for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
            s_slots[i] = store.slots[i];
            s_slots[i].id = i;
            s_slots[i].name[SERVO_NAME_MAX_LEN - 1] = '\0';
            if (s_slots[i].active) {
                if (!servo_is_valid_gpio(s_slots[i].gpio)) {
                    s_slots[i].active = false;
                    s_slots[i].gpio = -1;
                    continue;
                }
                s_slots[i].min_angle = clamp_int(s_slots[i].min_angle, 0, 180);
                s_slots[i].max_angle = clamp_int(s_slots[i].max_angle, s_slots[i].min_angle, 180);
                s_slots[i].trim = clamp_int(s_slots[i].trim, -45, 45);
                s_slots[i].side = clamp_int(s_slots[i].side, SERVO_SIDE_CENTER, SERVO_SIDE_RIGHT);
                // Always boot safely at min_angle
                s_slots[i].angle = s_slots[i].min_angle;
                if (s_slots[i].name[0] == '\0') {
                    snprintf(s_slots[i].name, SERVO_NAME_MAX_LEN, "Servo_%d", i + 1);
                }
            }
        }
    }
}

void servo_controller_init(void) {
    if (!s_servo_mutex) {
        s_servo_mutex = xSemaphoreCreateRecursiveMutex();
    }

    ledc_timer_config_t ledc_timer = {};
    ledc_timer.speed_mode      = LEDC_MODE;
    ledc_timer.duty_resolution = LEDC_DUTY_RES;
    ledc_timer.timer_num       = LEDC_TIMER;
    ledc_timer.freq_hz         = LEDC_FREQUENCY;
    ledc_timer.clk_cfg         = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    lock_servo();
    load_servos_nvs();
    int active_count = 0;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) {
            attach_slot_channel(i);
            active_count++;
            ESP_LOGI(TAG, "Servo[%d] '%s' ready on GPIO %d (Side:%d, Range:%d-%d, Trim:%+d, Inv:%d)",
                     i, s_slots[i].name, s_slots[i].gpio, s_slots[i].side,
                     s_slots[i].min_angle, s_slots[i].max_angle, s_slots[i].trim,
                     s_slots[i].inverted ? 1 : 0);
        }
    }
    unlock_servo();

    ESP_LOGI(TAG, "Multi-Servo Controller initialized (%d active channel(s), max %d)",
             active_count, SERVO_MAX_SLOTS);
}

void servo_set_angle(int angle) {
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) {
            s_slots[i].angle = clamp_int(angle, s_slots[i].min_angle, s_slots[i].max_angle);
            apply_slot_pwm(i);
        }
    }
    unlock_servo();
}

int servo_get_angle(void) {
    int angle = SERVO_MIN_ANGLE;
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) {
            angle = s_slots[i].angle;
            break;
        }
    }
    unlock_servo();
    return angle;
}

int servo_get_global_max_angle(void) {
    int max_ang = SERVO_MAX_ANGLE;
    bool found = false;
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) {
            if (!found || s_slots[i].max_angle > max_ang) {
                max_ang = s_slots[i].max_angle;
                found = true;
            }
        }
    }
    unlock_servo();
    return max_ang;
}

int servo_get_active_count(void) {
    int count = 0;
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) count++;
    }
    unlock_servo();
    return count;
}

bool servo_get_slot(int id, servo_slot_t *out_slot) {
    if (id < 0 || id >= SERVO_MAX_SLOTS || !out_slot) return false;
    lock_servo();
    *out_slot = s_slots[id];
    unlock_servo();
    return true;
}

int servo_add(int gpio, const char *name, int side, int min_ang, int max_ang, bool inverted) {
    if (!servo_is_valid_gpio(gpio)) {
        ESP_LOGW(TAG, "Rejected invalid servo GPIO %d", gpio);
        return -1;
    }

    lock_servo();
    if (is_gpio_used_by_other_servo(gpio, -1)) {
        unlock_servo();
        ESP_LOGW(TAG, "GPIO %d already assigned to another servo", gpio);
        return -1;
    }

    int free_id = -1;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (!s_slots[i].active) {
            free_id = i;
            break;
        }
    }

    if (free_id < 0) {
        unlock_servo();
        ESP_LOGW(TAG, "Max servo slots (%d) reached", SERVO_MAX_SLOTS);
        return -1;
    }

    int mn = clamp_int(min_ang, 0, 180);
    int mx = clamp_int(max_ang, mn, 180);

    s_slots[free_id].active = true;
    s_slots[free_id].id = free_id;
    s_slots[free_id].gpio = gpio;
    s_slots[free_id].side = clamp_int(side, SERVO_SIDE_CENTER, SERVO_SIDE_RIGHT);
    s_slots[free_id].min_angle = mn;
    s_slots[free_id].max_angle = mx;
    s_slots[free_id].angle = mn;
    s_slots[free_id].trim = 0;
    s_slots[free_id].inverted = inverted;

    if (name && name[0] != '\0') {
        strncpy(s_slots[free_id].name, name, SERVO_NAME_MAX_LEN - 1);
        s_slots[free_id].name[SERVO_NAME_MAX_LEN - 1] = '\0';
    } else {
        snprintf(s_slots[free_id].name, SERVO_NAME_MAX_LEN, "Servo_%d", free_id + 1);
    }

    attach_slot_channel(free_id);
    servo_save_nvs();
    unlock_servo();

    ESP_LOGI(TAG, "Added Servo[%d] '%s' on GPIO %d", free_id, s_slots[free_id].name, gpio);
    return free_id;
}

bool servo_remove(int id) {
    if (id < 0 || id >= SERVO_MAX_SLOTS) return false;
    lock_servo();
    if (!s_slots[id].active) {
        unlock_servo();
        return false;
    }

    int old_gpio = s_slots[id].gpio;
    s_slots[id].active = false;
    s_slots[id].gpio = -1;
    detach_slot_channel(id, old_gpio);
    servo_save_nvs();
    unlock_servo();

    ESP_LOGI(TAG, "Removed Servo[%d] (freed GPIO %d)", id, old_gpio);
    return true;
}

bool servo_update_config(int id, int gpio, const char *name, int side, int min_ang, int max_ang, int trim, bool inverted) {
    if (id < 0 || id >= SERVO_MAX_SLOTS) return false;
    if (!servo_is_valid_gpio(gpio)) return false;

    lock_servo();
    if (!s_slots[id].active || is_gpio_used_by_other_servo(gpio, id)) {
        unlock_servo();
        return false;
    }

    int old_gpio = s_slots[id].gpio;
    int mn = clamp_int(min_ang, 0, 180);
    int mx = clamp_int(max_ang, mn, 180);

    s_slots[id].gpio = gpio;
    s_slots[id].side = clamp_int(side, SERVO_SIDE_CENTER, SERVO_SIDE_RIGHT);
    s_slots[id].min_angle = mn;
    s_slots[id].max_angle = mx;
    s_slots[id].angle = clamp_int(s_slots[id].angle, mn, mx);
    s_slots[id].trim = clamp_int(trim, -45, 45);
    s_slots[id].inverted = inverted;

    if (name && name[0] != '\0') {
        strncpy(s_slots[id].name, name, SERVO_NAME_MAX_LEN - 1);
        s_slots[id].name[SERVO_NAME_MAX_LEN - 1] = '\0';
    }

    if (old_gpio != gpio) {
        detach_slot_channel(id, old_gpio);
        attach_slot_channel(id);
    } else {
        apply_slot_pwm(id);
    }

    servo_save_nvs();
    unlock_servo();
    return true;
}

bool servo_set_angle_id(int id, int angle) {
    if (id < 0 || id >= SERVO_MAX_SLOTS) return false;
    lock_servo();
    if (!s_slots[id].active) {
        unlock_servo();
        return false;
    }
    s_slots[id].angle = clamp_int(angle, s_slots[id].min_angle, s_slots[id].max_angle);
    apply_slot_pwm(id);
    unlock_servo();
    return true;
}

void servo_set_side_angle(int side, int angle) {
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active && (side == SERVO_SIDE_CENTER || s_slots[i].side == side)) {
            s_slots[i].angle = clamp_int(angle, s_slots[i].min_angle, s_slots[i].max_angle);
            apply_slot_pwm(i);
        }
    }
    unlock_servo();
}

bool servo_set_trim(int id, int trim) {
    if (id < 0 || id >= SERVO_MAX_SLOTS) return false;
    lock_servo();
    if (!s_slots[id].active) {
        unlock_servo();
        return false;
    }
    s_slots[id].trim = clamp_int(trim, -45, 45);
    apply_slot_pwm(id);
    unlock_servo();
    return true;
}

void servo_set_side_trim(int side, int trim) {
    int clamped = clamp_int(trim, -45, 45);
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active && (side == SERVO_SIDE_CENTER || s_slots[i].side == side)) {
            s_slots[i].trim = clamped;
            apply_slot_pwm(i);
        }
    }
    unlock_servo();
}

void servo_nudge_side_trim(int side, int delta) {
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active && (side == SERVO_SIDE_CENTER || s_slots[i].side == side)) {
            s_slots[i].trim = clamp_int(s_slots[i].trim + delta, -45, 45);
            apply_slot_pwm(i);
        }
    }
    unlock_servo();
}

void servo_reset_defaults(void) {
    lock_servo();
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (s_slots[i].active) {
            int old_gpio = s_slots[i].gpio;
            s_slots[i].active = false;
            detach_slot_channel(i, old_gpio);
        }
    }
    init_default_slots();
    attach_slot_channel(0);
    servo_save_nvs();
    unlock_servo();
    ESP_LOGI(TAG, "Servos reset to default (Slot 0: MainClaw on GPIO %d)", SERVO_PIN);
}

