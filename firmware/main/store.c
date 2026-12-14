#include "store.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "servo.h"
#include "motor.h"
#include "joystick.h"

static const char *TAG = "STORE";
#define NS "cfg"

static TaskHandle_t s_save_task = NULL;

bool store_get_blob(const char *key, void *buf, size_t *len)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    esp_err_t e = nvs_get_blob(h, key, buf, len);
    nvs_close(h);
    return e == ESP_OK;
}

bool store_set_blob(const char *key, const void *buf, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_blob(h, key, buf, len);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) ESP_LOGE(TAG, "save %s failed: %s", key, esp_err_to_name(e));
    return e == ESP_OK;
}

bool store_get_str(const char *key, char *buf, size_t buf_sz)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = buf_sz;
    esp_err_t e = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return e == ESP_OK;
}

bool store_set_str(const char *key, const char *value)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_str(h, key, value);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

void store_get_name(char *out, size_t out_sz)
{
    if (!store_get_str("bname", out, out_sz) || out[0] == 0) {
        strlcpy(out, DEFAULT_BLE_NAME, out_sz);
    }
}

bool store_set_name(const char *name)
{
    return store_set_str("bname", name);
}

void store_save_all_now(void)
{
    servo_save();
    motor_save();
    joy_save();
    ESP_LOGI(TAG, "configuration saved to flash");
}

static void save_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // Wait until no new request arrived for 1.2 s (protects flash from rapid trim clicks)
        while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1200)) > 0) {
        }
        store_save_all_now();
    }
}

void store_request_save(void)
{
    if (s_save_task) xTaskNotifyGive(s_save_task);
}

void store_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    xTaskCreate(save_task, "cfg_save", 3072, NULL, 3, &s_save_task);
}