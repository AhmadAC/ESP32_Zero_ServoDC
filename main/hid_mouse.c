#include "hid_mouse.h"

#include <string.h>
#include "esp_log.h"

#include "ble_link.h"

static const char *TAG = "HID";

// ---------------------------------------------------------------------------
// HID report layout (no report id):
//   byte0 = buttons (bit0 left, bit1 right, bit2 middle, bit3 back, bit4 forward)
//   byte1 = X (int8)  byte2 = Y (int8)  byte3 = wheel (int8)  byte4 = horizontal pan (int8)
// TinyUSB is intentionally not installed here so the ESP32-S3-Zero's single USB-C port
// stays in hardware USB-Serial-JTAG mode for Serial REPL and flashing.
// ---------------------------------------------------------------------------
static const uint8_t MOUSE_REPORT_DESC[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xA1, 0x01,        // Collection (Application)
    0x09, 0x01,        //   Usage (Pointer)
    0xA1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Buttons)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x05,        //     Usage Maximum (5)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x05,        //     Report Count (5)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x03,        //     Report Size (3)
    0x81, 0x03,        //     Input (Constant) - padding
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x03,        //     Report Count (3)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x05, 0x0C,        //     Usage Page (Consumer)
    0x0A, 0x38, 0x02,  //     Usage (AC Pan)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0xC0,              //   End Collection
    0xC0,              // End Collection
};

#define REPORT_LEN 5

static volatile int s_out = HID_OUT_BOTH;
static uint8_t s_mask = 0;
static uint8_t s_ble_sent_mask = 0;
static int s_ble_acc[3];
static int s_ble_pan;
static uint32_t s_tick = 0;

const uint8_t *hid_report_desc(size_t *len)
{
    if (len) *len = sizeof(MOUSE_REPORT_DESC);
    return MOUSE_REPORT_DESC;
}

void hid_init(const char *usb_product_name)
{
    (void)usb_product_name;
    ESP_LOGI(TAG, "BLE HID mouse ready (USB-Serial-JTAG preserved for Serial REPL)");
}

void hid_set_output(int mode)
{
    if (mode < HID_OUT_BLE || mode > HID_OUT_BOTH) mode = HID_OUT_BOTH;
    s_out = mode;
}

int hid_get_output(void)
{
    return s_out;
}

bool hid_usb_mounted(void)
{
    return false;
}

bool hid_ble_connected(void)
{
    return ble_link_hid_connected();
}

void hid_buttons(uint8_t mask)
{
    s_mask = mask;
}

static int cap(int v)
{
    if (v > 3000) return 3000;
    if (v < -3000) return -3000;
    return v;
}

void hid_move(int dx, int dy, int wheel, int pan)
{
    if (!dx && !dy && !wheel && !pan) return;
    if (s_out != HID_OUT_USB && ble_link_hid_connected()) {
        s_ble_acc[0] = cap(s_ble_acc[0] + dx);
        s_ble_acc[1] = cap(s_ble_acc[1] + dy);
        s_ble_acc[2] = cap(s_ble_acc[2] + wheel);
        s_ble_pan = cap(s_ble_pan + pan);
    }
}

static int8_t take8(int *acc)
{
    int v = *acc;
    if (v > 127) v = 127;
    if (v < -127) v = -127;
    *acc -= v;
    return (int8_t)v;
}

static bool pending(const int *acc, int pan)
{
    return acc[0] || acc[1] || acc[2] || pan;
}

void hid_flush(void)
{
    s_tick++;
    if (s_out != HID_OUT_USB && ble_link_hid_connected()) {
        bool btn_changed = (s_mask != s_ble_sent_mask);
        bool motion = pending(s_ble_acc, s_ble_pan) && ((s_tick & 1) == 0);
        if (btn_changed || motion) {
            int a0 = s_ble_acc[0], a1 = s_ble_acc[1], a2 = s_ble_acc[2], ap = s_ble_pan;
            uint8_t rep[REPORT_LEN];
            rep[0] = s_mask;
            rep[1] = (uint8_t)take8(&s_ble_acc[0]);
            rep[2] = (uint8_t)take8(&s_ble_acc[1]);
            rep[3] = (uint8_t)take8(&s_ble_acc[2]);
            rep[4] = (uint8_t)take8(&s_ble_pan);
            if (ble_link_hid_send(rep, REPORT_LEN)) {
                s_ble_sent_mask = s_mask;
            } else {
                s_ble_acc[0] = a0; s_ble_acc[1] = a1; s_ble_acc[2] = a2; s_ble_pan = ap;
            }
        }
    } else {
        s_ble_acc[0] = s_ble_acc[1] = s_ble_acc[2] = 0;
        s_ble_pan = 0;
        s_ble_sent_mask = s_mask;
    }
}