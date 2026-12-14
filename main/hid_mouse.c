#include "hid_mouse.h"

#include <string.h>
#include "esp_log.h"
#include "tinyusb.h"
#include "class/hid/hid_device.h"

#include "ble_link.h"

static const char *TAG = "HID";

// ---------------------------------------------------------------------------
// One report layout for both USB and BLE (no report id):
//   byte0 = buttons (bit0 left, bit1 right, bit2 middle, bit3 back, bit4 forward)
//   byte1 = X (int8)  byte2 = Y (int8)  byte3 = wheel (int8)  byte4 = horizontal pan (int8)
// The first three bytes are also the standard "boot mouse" layout.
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

static const uint8_t USB_CONFIG_DESC[] = {
    // config number, interface count, string index, total length, attributes, power (mA)
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    // interface, string index, boot protocol, report desc len, EP in, EP size, interval (ms)
    TUD_HID_DESCRIPTOR(0, 4, HID_ITF_PROTOCOL_MOUSE, sizeof(MOUSE_REPORT_DESC), 0x81, 8, 10),
};

static const char s_lang[] = {0x09, 0x04, 0};
static char s_product[40] = "ESP32S3-Servo";
static const char *s_usb_strings[5] = {
    s_lang,           // 0: language id (English)
    "Espressif",      // 1: manufacturer
    s_product,        // 2: product  (= Bluetooth name, applied at boot)
    "ESP32S3-0001",   // 3: serial
    "Joystick Mouse", // 4: HID interface
};

const uint8_t *hid_report_desc(size_t *len)
{
    if (len) *len = sizeof(MOUSE_REPORT_DESC);
    return MOUSE_REPORT_DESC;
}

// --- TinyUSB HID callbacks -------------------------------------------------
uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return MOUSE_REPORT_DESC;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)bufsize;
}

// --- state -------------------------------------------------------------------
static volatile int s_out = HID_OUT_BOTH;
static uint8_t s_mask = 0;
static uint8_t s_usb_sent_mask = 0;
static uint8_t s_ble_sent_mask = 0;
static int s_usb_acc[3];   // x, y, wheel
static int s_usb_pan;
static int s_ble_acc[3];
static int s_ble_pan;
static uint32_t s_tick = 0;

void hid_init(const char *usb_product_name)
{
    if (usb_product_name && usb_product_name[0]) {
        strlcpy(s_product, usb_product_name, sizeof(s_product));
    }
    tinyusb_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.device_descriptor = NULL;                 // default descriptor (Espressif VID/PID)
    cfg.string_descriptor = s_usb_strings;
    cfg.string_descriptor_count = sizeof(s_usb_strings) / sizeof(s_usb_strings[0]);
    cfg.external_phy = false;
    cfg.configuration_descriptor = USB_CONFIG_DESC;
    esp_err_t e = tinyusb_driver_install(&cfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB install failed: %s (USB mouse disabled)", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "USB HID mouse ready on native USB port");
    }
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
    return tud_mounted();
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
    int out = s_out;
    if (out != HID_OUT_BLE && tud_mounted()) {
        s_usb_acc[0] = cap(s_usb_acc[0] + dx);
        s_usb_acc[1] = cap(s_usb_acc[1] + dy);
        s_usb_acc[2] = cap(s_usb_acc[2] + wheel);
        s_usb_pan = cap(s_usb_pan + pan);
    }
    if (out != HID_OUT_USB && ble_link_hid_connected()) {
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
    int out = s_out;

    // ---- USB (every tick, 100 Hz) ----
    if (out != HID_OUT_BLE && tud_mounted()) {
        if (s_mask != s_usb_sent_mask || pending(s_usb_acc, s_usb_pan)) {
            if (tud_suspended()) {
                tud_remote_wakeup();
            } else if (tud_hid_ready()) {
                int a0 = s_usb_acc[0], a1 = s_usb_acc[1], a2 = s_usb_acc[2], ap = s_usb_pan;
                uint8_t rep[REPORT_LEN];
                rep[0] = s_mask;
                rep[1] = (uint8_t)take8(&s_usb_acc[0]);
                rep[2] = (uint8_t)take8(&s_usb_acc[1]);
                rep[3] = (uint8_t)take8(&s_usb_acc[2]);
                rep[4] = (uint8_t)take8(&s_usb_pan);
                if (tud_hid_report(0, rep, REPORT_LEN)) {
                    s_usb_sent_mask = s_mask;
                } else {   // not accepted: keep the movement for the next tick
                    s_usb_acc[0] = a0; s_usb_acc[1] = a1; s_usb_acc[2] = a2; s_usb_pan = ap;
                }
            }
        }
    } else {
        s_usb_acc[0] = s_usb_acc[1] = s_usb_acc[2] = 0;
        s_usb_pan = 0;
        s_usb_sent_mask = s_mask;
    }

    // ---- Bluetooth (button changes immediately, motion at ~50 Hz) ----
    if (out != HID_OUT_USB && ble_link_hid_connected()) {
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
