#pragma once
// BLE peripheral: Nordic-UART style config channel (web app) + HID-over-GATT mouse.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void ble_link_init(const char *name);

// Change the advertised / GAP name immediately and re-advertise.
void ble_link_set_name(const char *name);
const char *ble_link_get_name(void);

// Queue one text line for the UART TX characteristic.
// conn < 0 -> every subscribed connection.   Safe to call from any task.
void ble_link_send_line(int conn, const char *line);

// HID mouse notifications (5-byte report). Returns true if at least one host received it.
bool ble_link_hid_send(const uint8_t *report, size_t len);
bool ble_link_hid_connected(void);

// Delete every stored pairing (use when a PC refuses to reconnect).
void ble_link_clear_bonds(void);

#ifdef __cplusplus
}
#endif
