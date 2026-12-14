#pragma once
// Tiny NVS wrapper + debounced "save everything" task.

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEFAULT_BLE_NAME "ESP32S3-Servo"
#define BLE_NAME_MAX 24

void store_init(void);

bool store_get_blob(const char *key, void *buf, size_t *len);
bool store_set_blob(const char *key, const void *buf, size_t len);
bool store_get_str(const char *key, char *buf, size_t buf_sz);
bool store_set_str(const char *key, const char *value);

// Bluetooth advertising name (shared by BLE adv, GAP name and USB product string)
void store_get_name(char *out, size_t out_sz);
bool store_set_name(const char *name);

// Config changes call this; the real flash write happens ~1.2 s after the last request.
void store_request_save(void);
void store_save_all_now(void);

#ifdef __cplusplus
}
#endif
