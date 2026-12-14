#include "joystick.h"
#include "servo_controller.h"
#include "command_processor.h"
#include "console_serial.h"
#include "ble_server.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "JOYSTICK";

static adc_oneshot_unit_handle_t adc1_handle = NULL;
static SemaphoreHandle_t s_joy_mutex = NULL;
static volatile bool s_recalibrate = true;

#define ADC_EFF_MIN         100.0f
#define ADC_EFF_MAX         3995.0f
#define ADC_MIN_SPAN        200.0f
#define DEADZONE_NORM       0.14f
#define EMA_ALPHA           0.45f
#define RESPONSE_GAMMA      1.35f
#define ADC_AVG_SAMPLES     8

// Expected rest window for a connected 10k/5k joystick potentiometer at VCC/2 (3.3V)
#define JOY_DISCONNECTED_MIN 900.0f
#define JOY_DISCONNECTED_MAX 3200.0f
#define JOY_MAX_REST_SPREAD  350.0f

#define NUM_BUTTONS 5

static int s_pin_vrx = (int)JOYSTICK_ADC_VRX_PIN;
static int s_pin_vry = (int)JOYSTICK_ADC_VRY_PIN;
static int s_btn_pins[NUM_BUTTONS] = {
    (int)JOYSTICK_SW_PIN,
    (int)JOYSTICK_BTN1_PIN,
    (int)JOYSTICK_BTN2_PIN,
    (int)JOYSTICK_BTN3_PIN,
    (int)JOYSTICK_BTN4_PIN
};

static bool gpio_to_adc1_channel(int gpio, adc_channel_t *out_ch) {
    if (gpio < 1 || gpio > 10 || out_ch == NULL) return false;
    *out_ch = (adc_channel_t)(gpio - 1);
    return true;
}

static bool is_valid_btn_pin(int gpio) {
    return (gpio == -1) || servo_is_valid_gpio(gpio);
}

static bool is_valid_adc_pin(int gpio) {
    return (gpio == -1) || (gpio >= 1 && gpio <= 10);
}

static void load_joystick_nvs(void) {
    nvs_handle_t handle;
    if (nvs_open("joy_cfg", NVS_READONLY, &handle) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(handle, "vrx", &v) == ESP_OK && is_valid_adc_pin(v)) s_pin_vrx = v;
        if (nvs_get_i32(handle, "vry", &v) == ESP_OK && is_valid_adc_pin(v)) s_pin_vry = v;
        if (nvs_get_i32(handle, "sw",  &v) == ESP_OK && is_valid_btn_pin(v)) s_btn_pins[0] = v;
        if (nvs_get_i32(handle, "k1",  &v) == ESP_OK && is_valid_btn_pin(v)) s_btn_pins[1] = v;
        if (nvs_get_i32(handle, "k2",  &v) == ESP_OK && is_valid_btn_pin(v)) s_btn_pins[2] = v;
        if (nvs_get_i32(handle, "k3",  &v) == ESP_OK && is_valid_btn_pin(v)) s_btn_pins[3] = v;
        if (nvs_get_i32(handle, "k4",  &v) == ESP_OK && is_valid_btn_pin(v)) s_btn_pins[4] = v;
        nvs_close(handle);
    }
}

static void save_joystick_nvs(void) {
    nvs_handle_t handle;
    if (nvs_open("joy_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "vrx", s_pin_vrx);
        nvs_set_i32(handle, "vry", s_pin_vry);
        nvs_set_i32(handle, "sw",  s_btn_pins[0]);
        nvs_set_i32(handle, "k1",  s_btn_pins[1]);
        nvs_set_i32(handle, "k2",  s_btn_pins[2]);
        nvs_set_i32(handle, "k3",  s_btn_pins[3]);
        nvs_set_i32(handle, "k4",  s_btn_pins[4]);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static void apply_hardware_pins_locked(void) {
    adc_oneshot_chan_cfg_t config = {};
    config.atten = ADC_ATTEN_DB_12;
    config.bitwidth = ADC_BITWIDTH_DEFAULT;

    adc_channel_t ch = ADC_CHANNEL_0;
    if (gpio_to_adc1_channel(s_pin_vrx, &ch)) {
        adc_oneshot_config_channel(adc1_handle, ch, &config);
    }
    if (gpio_to_adc1_channel(s_pin_vry, &ch)) {
        adc_oneshot_config_channel(adc1_handle, ch, &config);
    }

    uint64_t mask = 0;
    for (int i = 0; i < NUM_BUTTONS; i++) {
        if (s_btn_pins[i] >= 0) {
            mask |= (1ULL << s_btn_pins[i]);
        }
    }
    if (mask != 0) {
        gpio_config_t btn_cfg = {};
        btn_cfg.mode = GPIO_MODE_INPUT;
        btn_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        btn_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        btn_cfg.intr_type = GPIO_INTR_DISABLE;
        btn_cfg.pin_bit_mask = mask;
        gpio_config(&btn_cfg);
    }
}

bool joystick_set_pins(int vrx, int vry, int sw, int k1, int k2, int k3, int k4) {
    if (!is_valid_adc_pin(vrx) || !is_valid_adc_pin(vry)) {
        return false;
    }
    if (!is_valid_btn_pin(sw) || !is_valid_btn_pin(k1) ||
        !is_valid_btn_pin(k2) || !is_valid_btn_pin(k3) || !is_valid_btn_pin(k4)) {
        return false;
    }

    xSemaphoreTake(s_joy_mutex, portMAX_DELAY);

    for (int i = 0; i < NUM_BUTTONS; i++) {
        if (s_btn_pins[i] >= 0) {
            gpio_reset_pin((gpio_num_t)s_btn_pins[i]);
        }
    }

    s_pin_vrx = vrx;
    s_pin_vry = vry;
    s_btn_pins[0] = sw;
    s_btn_pins[1] = k1;
    s_btn_pins[2] = k2;
    s_btn_pins[3] = k3;
    s_btn_pins[4] = k4;

    apply_hardware_pins_locked();
    save_joystick_nvs();
    s_recalibrate = true;

    xSemaphoreGive(s_joy_mutex);

    ESP_LOGI(TAG, "Joystick pins updated: VRX=%d VRY=%d SW=%d K1=%d K2=%d K3=%d K4=%d",
             vrx, vry, sw, k1, k2, k3, k4);
    return true;
}

void joystick_get_pins(int *vrx, int *vry, int *sw, int *k1, int *k2, int *k3, int *k4) {
    xSemaphoreTake(s_joy_mutex, portMAX_DELAY);
    if (vrx) *vrx = s_pin_vrx;
    if (vry) *vry = s_pin_vry;
    if (sw)  *sw  = s_btn_pins[0];
    if (k1)  *k1  = s_btn_pins[1];
    if (k2)  *k2  = s_btn_pins[2];
    if (k3)  *k3  = s_btn_pins[3];
    if (k4)  *k4  = s_btn_pins[4];
    xSemaphoreGive(s_joy_mutex);
}

static float read_adc_avg(adc_channel_t channel, int samples) {
    long sum = 0;
    int valid = 0;
    for (int i = 0; i < samples; i++) {
        int val = 0;
        if (adc_oneshot_read(adc1_handle, channel, &val) == ESP_OK) {
            sum += val;
            valid++;
        }
    }
    if (valid == 0) return 2048.0f;
    return (float)sum / (float)valid;
}

static float normalize_axis(float val, float center) {
    float delta = val - center;
    if (delta >= 0.0f) {
        float span = ADC_EFF_MAX - center;
        if (span < ADC_MIN_SPAN) span = ADC_MIN_SPAN;
        float n = delta / span;
        return (n > 1.0f) ? 1.0f : n;
    } else {
        float span = center - ADC_EFF_MIN;
        if (span < ADC_MIN_SPAN) span = ADC_MIN_SPAN;
        float n = delta / span;
        return (n < -1.0f) ? -1.0f : n;
    }
}

static void joystick_poll_task(void *pvParameters) {
    (void)pvParameters;

    float center_x = 2048.0f;
    float center_y = 2048.0f;
    float filt_x = 2048.0f;
    float filt_y = 2048.0f;

    bool joystick_attached = false;
    bool was_deflected = false;
    uint8_t sustained_deflect_count = 0;
    const uint8_t DEFLECT_DEBOUNCE_SAMPLES = 3;

    int last_applied_angle = servo_get_angle();
    bool pending_notify = false;
    TickType_t last_notify_tick = 0;

    uint8_t press_count[NUM_BUTTONS] = {0};
    uint8_t release_count[NUM_BUTTONS] = {0};
    bool btn_state[NUM_BUTTONS] = {false};
    const uint8_t DEBOUNCE_THRESHOLD = 3;

    while (1) {
        xSemaphoreTake(s_joy_mutex, portMAX_DELAY);

        adc_channel_t ch_x = ADC_CHANNEL_0;
        adc_channel_t ch_y = ADC_CHANNEL_1;
        bool has_x = gpio_to_adc1_channel(s_pin_vrx, &ch_x);
        bool has_y = gpio_to_adc1_channel(s_pin_vry, &ch_y);

        if (s_recalibrate) {
            s_recalibrate = false;
            float accum_x = 0.0f;
            float accum_y = 0.0f;
            float min_x = 4096.0f, max_x = 0.0f;
            float min_y = 4096.0f, max_y = 0.0f;
            const int CAL_SAMPLES = 16;

            for (int i = 0; i < CAL_SAMPLES; i++) {
                if (has_x) {
                    float vx = read_adc_avg(ch_x, 4);
                    accum_x += vx;
                    if (vx < min_x) min_x = vx;
                    if (vx > max_x) max_x = vx;
                }
                if (has_y) {
                    float vy = read_adc_avg(ch_y, 4);
                    accum_y += vy;
                    if (vy < min_y) min_y = vy;
                    if (vy > max_y) max_y = vy;
                }
                vTaskDelay(pdMS_TO_TICKS(4));
            }

            float avg_x = has_x ? (accum_x / (float)CAL_SAMPLES) : 2048.0f;
            float avg_y = has_y ? (accum_y / (float)CAL_SAMPLES) : 2048.0f;
            float spread_x = max_x - min_x;
            float spread_y = max_y - min_y;

            // Check if pins are within sensible potentiometer rest ranges
            bool x_valid = (!has_x) || (avg_x >= JOY_DISCONNECTED_MIN && avg_x <= JOY_DISCONNECTED_MAX && spread_x < JOY_MAX_REST_SPREAD);
            bool y_valid = (!has_y) || (avg_y >= JOY_DISCONNECTED_MIN && avg_y <= JOY_DISCONNECTED_MAX && spread_y < JOY_MAX_REST_SPREAD);

            if ((has_x || has_y) && (!x_valid || !y_valid)) {
                joystick_attached = false;
                ESP_LOGW(TAG, "No PS2 Joystick detected on ADC pins (floating/disconnected: X=%.1f, Y=%.1f). Polling paused.",
                         avg_x, avg_y);
            } else {
                joystick_attached = (has_x || has_y);
                center_x = avg_x;
                center_y = avg_y;
                filt_x = center_x;
                filt_y = center_y;
                if (joystick_attached) {
                    ESP_LOGI(TAG, "PS2 Joystick Calibrated -> X:%.1f (GP%d), Y:%.1f (GP%d)",
                             center_x, s_pin_vrx, center_y, s_pin_vry);
                }
            }

            for (int b = 0; b < NUM_BUTTONS; b++) {
                press_count[b] = 0;
                release_count[b] = 0;
                btn_state[b] = false;
            }
            sustained_deflect_count = 0;
            was_deflected = false;
        }

        // If no joystick is attached, periodically test for connection without spamming
        if (!joystick_attached && (has_x || has_y)) {
            xSemaphoreGive(s_joy_mutex);
            vTaskDelay(pdMS_TO_TICKS(1000));
            xSemaphoreTake(s_joy_mutex, portMAX_DELAY);
            float tx = has_x ? read_adc_avg(ch_x, 4) : 2048.0f;
            float ty = has_y ? read_adc_avg(ch_y, 4) : 2048.0f;
            if ((!has_x || (tx >= JOY_DISCONNECTED_MIN && tx <= JOY_DISCONNECTED_MAX)) &&
                (!has_y || (ty >= JOY_DISCONNECTED_MIN && ty <= JOY_DISCONNECTED_MAX))) {
                s_recalibrate = true; // Joystick plugged in, trigger full calibration
            }
            xSemaphoreGive(s_joy_mutex);
            continue;
        }

        // 1. Analog Joystick Axes
        if (joystick_attached) {
            float nx = 0.0f;
            float ny = 0.0f;

            if (has_x) {
                float raw_x = read_adc_avg(ch_x, ADC_AVG_SAMPLES);
                filt_x += EMA_ALPHA * (raw_x - filt_x);
                nx = normalize_axis(filt_x, center_x);
            }
            if (has_y) {
                float raw_y = read_adc_avg(ch_y, ADC_AVG_SAMPLES);
                filt_y += EMA_ALPHA * (raw_y - filt_y);
                ny = normalize_axis(filt_y, center_y);
            }

            float mag = sqrtf((nx * nx) + (ny * ny));
            if (mag > 1.0f) mag = 1.0f;

            bool cur_auto_retract = command_get_auto_retract();
            bool raw_deflected = (mag > DEADZONE_NORM);

            // Require consecutive deflection samples to filter electrical/RF spikes
            if (raw_deflected) {
                if (sustained_deflect_count < DEFLECT_DEBOUNCE_SAMPLES) {
                    sustained_deflect_count++;
                }
            } else {
                if (sustained_deflect_count > 0) {
                    sustained_deflect_count--;
                }
            }

            bool in_deflection = (sustained_deflect_count >= DEFLECT_DEBOUNCE_SAMPLES);

            if (in_deflection) {
                if (!was_deflected) {
                    was_deflected = true;
                    last_applied_angle = servo_get_angle();
                }

                float effective = (mag - DEADZONE_NORM) / (1.0f - DEADZONE_NORM);
                if (effective < 0.0f) effective = 0.0f;
                if (effective > 1.0f) effective = 1.0f;

                int max_ang = servo_get_global_max_angle();
                float curved = powf(effective, RESPONSE_GAMMA);
                int target_angle = (int)lroundf(curved * (float)(max_ang - SERVO_MIN_ANGLE)) + SERVO_MIN_ANGLE;

                if (target_angle < SERVO_MIN_ANGLE) target_angle = SERVO_MIN_ANGLE;
                if (target_angle > max_ang) target_angle = max_ang;

                if (target_angle != last_applied_angle) {
                    last_applied_angle = target_angle;
                    servo_set_angle(target_angle);
                    pending_notify = true;
                }

                if (pending_notify && (xTaskGetTickCount() - last_notify_tick) >= pdMS_TO_TICKS(60)) {
                    command_notify_status();
                    last_notify_tick = xTaskGetTickCount();
                    pending_notify = false;
                }
            } else {
                if (was_deflected) {
                    was_deflected = false;
                    // Only perform auto-retract and print if the servo was open (> 0 deg)
                    if (cur_auto_retract) {
                        if (servo_get_angle() > SERVO_MIN_ANGLE || last_applied_angle > SERVO_MIN_ANGLE) {
                            servo_set_angle(SERVO_MIN_ANGLE);
                            last_applied_angle = SERVO_MIN_ANGLE;
                            pending_notify = false;
                            command_notify_status();
                            last_notify_tick = xTaskGetTickCount();
                            console_print(">> PS2 Joystick Centered -> Auto-Retracted to 0 deg\n");
                            ble_server_send_notify("AUTORETRACT:RETRACTED\n");
                        }
                    } else if (pending_notify) {
                        command_notify_status();
                        last_notify_tick = xTaskGetTickCount();
                        pending_notify = false;
                    }
                } else if (pending_notify) {
                    command_notify_status();
                    last_notify_tick = xTaskGetTickCount();
                    pending_notify = false;
                }
            }
        }

        // 2. Push Buttons
        for (int b = 0; b < NUM_BUTTONS; b++) {
            if (s_btn_pins[b] < 0) continue;

            int level = gpio_get_level((gpio_num_t)s_btn_pins[b]);
            bool is_down = (level == 0);

            if (is_down) {
                release_count[b] = 0;
                if (press_count[b] < DEBOUNCE_THRESHOLD) {
                    press_count[b]++;
                    if (press_count[b] >= DEBOUNCE_THRESHOLD && !btn_state[b]) {
                        btn_state[b] = true;

                        if (b == 0) {
                            bool current_mode = command_get_auto_retract();
                            command_set_auto_retract(!current_mode);
                            char log_msg[64];
                            snprintf(log_msg, sizeof(log_msg), ">> [Joystick SW] Auto-Retract Toggled: %s\n",
                                     !current_mode ? "ON" : "OFF");
                            console_print(log_msg);
                        } else if (b == 1) {
                            int max_a = servo_get_global_max_angle();
                            servo_set_angle(max_a);
                            console_print(">> [Joystick K1] -> Full Open\n");
                            command_notify_status();
                        } else if (b == 2) {
                            servo_set_angle(90);
                            console_print(">> [Joystick K2] -> Neutral 90 deg\n");
                            command_notify_status();
                        } else if (b == 3) {
                            servo_set_angle(45);
                            console_print(">> [Joystick K3] -> 45 deg\n");
                            command_notify_status();
                        } else if (b == 4) {
                            servo_set_angle(0);
                            console_print(">> [Joystick K4] -> Full Close (0 deg)\n");
                            command_notify_status();
                        }
                    }
                }
            } else {
                press_count[b] = 0;
                if (btn_state[b]) {
                    if (release_count[b] < DEBOUNCE_THRESHOLD) {
                        release_count[b]++;
                        if (release_count[b] >= DEBOUNCE_THRESHOLD) {
                            btn_state[b] = false;
                            release_count[b] = 0;

                            if (command_get_auto_retract() && (b == 1 || b == 2 || b == 3)) {
                                if (servo_get_angle() > SERVO_MIN_ANGLE) {
                                    servo_set_angle(SERVO_MIN_ANGLE);
                                    console_print(">> [Joystick Button Released] -> Auto-Retracted to 0 deg\n");
                                    command_notify_status();
                                }
                            }
                        }
                    }
                } else {
                    release_count[b] = 0;
                }
            }
        }

        xSemaphoreGive(s_joy_mutex);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void joystick_init(void) {
    s_joy_mutex = xSemaphoreCreateMutex();
    load_joystick_nvs();

    adc_oneshot_unit_init_cfg_t init_config1 = {};
    init_config1.unit_id = ADC_UNIT_1;
    init_config1.clk_src = ADC_RTC_CLK_SRC_DEFAULT;
    init_config1.ulp_mode = ADC_ULP_MODE_DISABLE;
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config1, &adc1_handle));

    xSemaphoreTake(s_joy_mutex, portMAX_DELAY);
    apply_hardware_pins_locked();
    xSemaphoreGive(s_joy_mutex);

    xTaskCreatePinnedToCore(joystick_poll_task, "joystick_task", 4096, NULL, 4, NULL, 1);

    ESP_LOGI(TAG, "PS2 Joystick initialized (VRX:%d, VRY:%d, SW:%d, K1..K4:%d,%d,%d,%d)",
             s_pin_vrx, s_pin_vry, s_btn_pins[0], s_btn_pins[1], s_btn_pins[2], s_btn_pins[3], s_btn_pins[4]);
}