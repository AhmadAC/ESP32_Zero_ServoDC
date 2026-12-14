

#include "keypad.h"
#include "servo_controller.h"
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_rom_sys.h"

static const char *TAG = "KEYPAD";

static int s_row_pins[4] = { 13, 14, 15, 16 };
static int s_col_pins[4] = { 17, 18, 21, 38 };

static const char *DEFAULT_COMMANDS[KEYPAD_NUM_KEYS] = {
    "0",          // Key 1  (R1C1): Full Close
    "45",         // Key 2  (R1C2): 45 degrees
    "90",         // Key 3  (R1C3): Half Open (Neutral)
    "180",        // Key 4  (R1C4): Full Open
    "nudge -10",  // Key 5  (R2C1): Nudge Close 10 deg
    "135",        // Key 6  (R2C2): 135 degrees
    "nudge +10",  // Key 7  (R2C3): Nudge Open 10 deg
    "bark",       // Key 8  (R2C4): Bark Sound
    "nudge -2",   // Key 9  (R3C1): Fine Nudge Close 2 deg
    "beep",       // Key 10 (R3C2): Diagnostic Tone
    "nudge +2",   // Key 11 (R3C3): Fine Nudge Open 2 deg
    "stop",       // Key 12 (R3C4): Stop Audio
    "vol -10",    // Key 13 (R4C1): Volume -10%
    "vol 50",     // Key 14 (R4C2): Volume 50%
    "vol +10",    // Key 15 (R4C3): Volume +10%
    "status"      // Key 16 (R4C4): Print Status
};

static char s_commands[KEYPAD_NUM_KEYS][KEYPAD_CMD_MAX_LEN];
static keypad_event_callback_t s_event_callback = NULL;
static SemaphoreHandle_t s_kp_mutex = NULL;
static volatile bool s_reset_debounce = false;

static bool is_valid_kp_pin(int gpio) {
    return (gpio == -1) || servo_is_valid_gpio(gpio);
}

static void apply_keypad_gpio_locked(void) {
    uint64_t row_mask = 0;
    for (int i = 0; i < 4; i++) {
        if (s_row_pins[i] >= 0) row_mask |= (1ULL << s_row_pins[i]);
    }
    if (row_mask != 0) {
        gpio_config_t row_cfg = {};
        row_cfg.mode = GPIO_MODE_OUTPUT;
        row_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
        row_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        row_cfg.intr_type = GPIO_INTR_DISABLE;
        row_cfg.pin_bit_mask = row_mask;
        gpio_config(&row_cfg);
        for (int i = 0; i < 4; i++) {
            if (s_row_pins[i] >= 0) gpio_set_level((gpio_num_t)s_row_pins[i], 1);
        }
    }

    uint64_t col_mask = 0;
    for (int i = 0; i < 4; i++) {
        if (s_col_pins[i] >= 0) col_mask |= (1ULL << s_col_pins[i]);
    }
    if (col_mask != 0) {
        gpio_config_t col_cfg = {};
        col_cfg.mode = GPIO_MODE_INPUT;
        col_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        col_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        col_cfg.intr_type = GPIO_INTR_DISABLE;
        col_cfg.pin_bit_mask = col_mask;
        gpio_config(&col_cfg);
    }
}

static void keypad_load_nvs(void) {
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("keypad_cfg", NVS_READWRITE, &my_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS open failed (%s), loading in-memory defaults.", esp_err_to_name(err));
        for (int i = 0; i < KEYPAD_NUM_KEYS; i++) {
            strncpy(s_commands[i], DEFAULT_COMMANDS[i], KEYPAD_CMD_MAX_LEN - 1);
            s_commands[i][KEYPAD_CMD_MAX_LEN - 1] = '\0';
        }
        return;
    }

    int32_t saved_rows[4];
    size_t sz = sizeof(saved_rows);
    if (nvs_get_blob(my_handle, "rows", saved_rows, &sz) == ESP_OK && sz == sizeof(saved_rows)) {
        for (int i = 0; i < 4; i++) {
            if (is_valid_kp_pin(saved_rows[i])) s_row_pins[i] = saved_rows[i];
        }
    }

    int32_t saved_cols[4];
    sz = sizeof(saved_cols);
    if (nvs_get_blob(my_handle, "cols", saved_cols, &sz) == ESP_OK && sz == sizeof(saved_cols)) {
        for (int i = 0; i < 4; i++) {
            if (is_valid_kp_pin(saved_cols[i])) s_col_pins[i] = saved_cols[i];
        }
    }

    bool needs_commit = false;
    for (int i = 0; i < KEYPAD_NUM_KEYS; i++) {
        char nvs_key[8];
        snprintf(nvs_key, sizeof(nvs_key), "k%d", i + 1);

        size_t required_size = 0;
        err = nvs_get_str(my_handle, nvs_key, NULL, &required_size);
        if (err == ESP_OK && required_size > 0 && required_size <= KEYPAD_CMD_MAX_LEN) {
            nvs_get_str(my_handle, nvs_key, s_commands[i], &required_size);
        } else {
            strncpy(s_commands[i], DEFAULT_COMMANDS[i], KEYPAD_CMD_MAX_LEN - 1);
            s_commands[i][KEYPAD_CMD_MAX_LEN - 1] = '\0';
            nvs_set_str(my_handle, nvs_key, s_commands[i]);
            needs_commit = true;
        }
    }

    if (needs_commit) {
        nvs_commit(my_handle);
    }
    nvs_close(my_handle);
}

bool keypad_set_pins(const int rows[4], const int cols[4]) {
    if (!rows || !cols) return false;
    for (int i = 0; i < 4; i++) {
        if (!is_valid_kp_pin(rows[i]) || !is_valid_kp_pin(cols[i])) return false;
    }

    xSemaphoreTake(s_kp_mutex, portMAX_DELAY);

    for (int i = 0; i < 4; i++) {
        if (s_row_pins[i] >= 0) gpio_reset_pin((gpio_num_t)s_row_pins[i]);
        if (s_col_pins[i] >= 0) gpio_reset_pin((gpio_num_t)s_col_pins[i]);
        s_row_pins[i] = rows[i];
        s_col_pins[i] = cols[i];
    }

    apply_keypad_gpio_locked();
    s_reset_debounce = true;

    nvs_handle_t my_handle;
    if (nvs_open("keypad_cfg", NVS_READWRITE, &my_handle) == ESP_OK) {
        int32_t r32[4] = { rows[0], rows[1], rows[2], rows[3] };
        int32_t c32[4] = { cols[0], cols[1], cols[2], cols[3] };
        nvs_set_blob(my_handle, "rows", r32, sizeof(r32));
        nvs_set_blob(my_handle, "cols", c32, sizeof(c32));
        nvs_commit(my_handle);
        nvs_close(my_handle);
    }

    xSemaphoreGive(s_kp_mutex);
    ESP_LOGI(TAG, "Keypad pins updated: Rows(%d,%d,%d,%d) Cols(%d,%d,%d,%d)",
             rows[0], rows[1], rows[2], rows[3], cols[0], cols[1], cols[2], cols[3]);
    return true;
}

void keypad_get_pins(int rows[4], int cols[4]) {
    xSemaphoreTake(s_kp_mutex, portMAX_DELAY);
    for (int i = 0; i < 4; i++) {
        if (rows) rows[i] = s_row_pins[i];
        if (cols) cols[i] = s_col_pins[i];
    }
    xSemaphoreGive(s_kp_mutex);
}

bool keypad_set_key_command(int key_index, const char *command) {
    if (key_index < 1 || key_index > KEYPAD_NUM_KEYS || command == NULL) {
        return false;
    }

    int idx = key_index - 1;
    strncpy(s_commands[idx], command, KEYPAD_CMD_MAX_LEN - 1);
    s_commands[idx][KEYPAD_CMD_MAX_LEN - 1] = '\0';

    nvs_handle_t my_handle;
    if (nvs_open("keypad_cfg", NVS_READWRITE, &my_handle) == ESP_OK) {
        char nvs_key[8];
        snprintf(nvs_key, sizeof(nvs_key), "k%d", key_index);
        nvs_set_str(my_handle, nvs_key, s_commands[idx]);
        nvs_commit(my_handle);
        nvs_close(my_handle);
        ESP_LOGI(TAG, "Key %d mapped to '%s' (Saved to NVS)", key_index, s_commands[idx]);
        return true;
    }
    return false;
}

const char* keypad_get_key_command(int key_index) {
    if (key_index < 1 || key_index > KEYPAD_NUM_KEYS) {
        return "";
    }
    return s_commands[key_index - 1];
}

void keypad_reset_defaults(void) {
    nvs_handle_t my_handle;
    bool nvs_ok = (nvs_open("keypad_cfg", NVS_READWRITE, &my_handle) == ESP_OK);

    for (int i = 0; i < KEYPAD_NUM_KEYS; i++) {
        strncpy(s_commands[i], DEFAULT_COMMANDS[i], KEYPAD_CMD_MAX_LEN - 1);
        s_commands[i][KEYPAD_CMD_MAX_LEN - 1] = '\0';
        if (nvs_ok) {
            char nvs_key[8];
            snprintf(nvs_key, sizeof(nvs_key), "k%d", i + 1);
            nvs_set_str(my_handle, nvs_key, s_commands[i]);
        }
    }

    if (nvs_ok) {
        nvs_commit(my_handle);
        nvs_close(my_handle);
    }
    ESP_LOGI(TAG, "Keypad restored to factory default actions.");
}

static void keypad_scan_task(void *pvParameters) {
    (void)pvParameters;
    uint8_t press_count[KEYPAD_NUM_KEYS] = {0};
    uint8_t release_count[KEYPAD_NUM_KEYS] = {0};
    bool key_active[KEYPAD_NUM_KEYS] = {false};
    const uint8_t DEBOUNCE_THRESHOLD = 2;

    while (1) {
        xSemaphoreTake(s_kp_mutex, portMAX_DELAY);

        if (s_reset_debounce) {
            s_reset_debounce = false;
            memset(press_count, 0, sizeof(press_count));
            memset(release_count, 0, sizeof(release_count));
            memset(key_active, 0, sizeof(key_active));
        }

        for (int r = 0; r < 4; r++) {
            if (s_row_pins[r] < 0) continue;

            gpio_set_level((gpio_num_t)s_row_pins[r], 0);
            esp_rom_delay_us(15);

            for (int c = 0; c < 4; c++) {
                if (s_col_pins[c] < 0) continue;

                int key_idx = (r * 4) + c;
                int level = gpio_get_level((gpio_num_t)s_col_pins[c]);
                bool is_down = (level == 0);

                if (is_down) {
                    release_count[key_idx] = 0;
                    if (press_count[key_idx] < DEBOUNCE_THRESHOLD) {
                        press_count[key_idx]++;
                        if (press_count[key_idx] >= DEBOUNCE_THRESHOLD && !key_active[key_idx]) {
                            key_active[key_idx] = true;
                            ESP_LOGI(TAG, "Key %d Pressed -> '%s'", key_idx + 1, s_commands[key_idx]);
                            if (s_event_callback != NULL && strlen(s_commands[key_idx]) > 0) {
                                s_event_callback(key_idx + 1, s_commands[key_idx], true);
                            }
                        }
                    }
                } else {
                    press_count[key_idx] = 0;
                    if (key_active[key_idx]) {
                        if (release_count[key_idx] < DEBOUNCE_THRESHOLD) {
                            release_count[key_idx]++;
                            if (release_count[key_idx] >= DEBOUNCE_THRESHOLD) {
                                key_active[key_idx] = false;
                                release_count[key_idx] = 0;
                                ESP_LOGI(TAG, "Key %d Released -> '%s'", key_idx + 1, s_commands[key_idx]);
                                if (s_event_callback != NULL && strlen(s_commands[key_idx]) > 0) {
                                    s_event_callback(key_idx + 1, s_commands[key_idx], false);
                                }
                            }
                        }
                    } else {
                        release_count[key_idx] = 0;
                    }
                }
            }

            gpio_set_level((gpio_num_t)s_row_pins[r], 1);
        }

        xSemaphoreGive(s_kp_mutex);
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

void keypad_init(keypad_event_callback_t callback) {
    s_event_callback = callback;
    s_kp_mutex = xSemaphoreCreateMutex();
    keypad_load_nvs();

    xSemaphoreTake(s_kp_mutex, portMAX_DELAY);
    apply_keypad_gpio_locked();
    xSemaphoreGive(s_kp_mutex);

    xTaskCreatePinnedToCore(keypad_scan_task, "keypad_scan_task", 3072, NULL, 4, NULL, 1);

    ESP_LOGI(TAG, "16-Matrix Keypad Driver Initialized (Rows:%d,%d,%d,%d | Cols:%d,%d,%d,%d)",
             s_row_pins[0], s_row_pins[1], s_row_pins[2], s_row_pins[3],
             s_col_pins[0], s_col_pins[1], s_col_pins[2], s_col_pins[3]);
}

