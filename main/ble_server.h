#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_DEVICE_NAME_MAX_LEN 24

typedef void (*ble_cmd_callback_t)(const char *cmd, void (*reply_fn)(const char *reply));

void ble_server_init(ble_cmd_callback_t cmd_handler);
bool ble_server_is_connected(void);
void ble_server_send_notify(const char *message);

const char *ble_server_get_name(void);
bool ble_server_set_name(const char *new_name);

#ifdef __cplusplus
}
#endif

