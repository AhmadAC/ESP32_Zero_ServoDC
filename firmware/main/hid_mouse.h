#pragma once
// Mouse output over USB (native USB port, TinyUSB HID) and Bluetooth LE (HID over GATT).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HID_OUT_BLE 0
#define HID_OUT_USB 1
#define HID_OUT_BOTH 2

#define HID_BTN_LEFT 0x01
#define HID_BTN_RIGHT 0x02
#define HID_BTN_MIDDLE 0x04
#define HID_BTN_BACK 0x08
#define HID_BTN_FWD 0x10

void hid_init(const char *usb_product_name);

// 0 = Bluetooth only, 1 = USB only, 2 = both
void hid_set_output(int mode);
int hid_get_output(void);

void hid_buttons(uint8_t mask);                       // absolute button state
void hid_move(int dx, int dy, int wheel, int pan);    // relative movement (accumulated)
void hid_flush(void);                                 // call every 10 ms

bool hid_usb_mounted(void);
bool hid_ble_connected(void);

// Shared by the BLE HID report map characteristic
const uint8_t *hid_report_desc(size_t *len);

#ifdef __cplusplus
}
#endif
