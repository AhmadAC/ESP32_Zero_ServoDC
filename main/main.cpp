// ESP32-S3-Zero Servo + DC Motor + PS2 Joystick Controller
//  - Web App (BLE UART): Real-time DC Motor & Servo control, GPIO re-mapping, naming
//  - Watch Integration (ESP-NOW): Direct watch-to-board control over 2.4GHz
//  - Joystick Mouse: BLE HID mouse simulation
//  - Serial REPL: Hardware USB-Serial-JTAG (single USB-C port) + UART0 console

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"

extern "C" {
#include "ble_link.h"
#include "cmd.h"
#include "espnow_servo.h"
#include "gpio_map.h"
#include "hid_mouse.h"
#include "joystick.h"
#include "motor.h"
#include "servo.h"
#include "store.h"
}

static const char *TAG = "MAIN";

static void console_print_str(const char *str)
{
    if (!str) return;
    size_t len = strlen(str);
    if (len == 0) return;
    uart_write_bytes(UART_NUM_0, str, len);
    usb_serial_jtag_write_bytes(str, len, 0);
}

static void console_reply(void *ctx, const char *line)
{
    (void)ctx;
    if (!line) return;
    console_print_str(line);
    console_print_str("\r\n");
}

static void console_task(void *arg)
{
    (void)arg;

    uart_config_t uart_cfg = {};
    uart_cfg.baud_rate = 115200;
    uart_cfg.data_bits = UART_DATA_8_BITS;
    uart_cfg.parity    = UART_PARITY_DISABLE;
    uart_cfg.stop_bits = UART_STOP_BITS_1;
    uart_cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_cfg.source_clk = UART_SCLK_DEFAULT;

    uart_param_config(UART_NUM_0, &uart_cfg);
    uart_driver_install(UART_NUM_0, 512, 512, 0, NULL, 0);

    usb_serial_jtag_driver_config_t usbjtag_cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb_serial_jtag_driver_install(&usbjtag_cfg);

    vTaskDelay(pdMS_TO_TICKS(300));
    console_print_str("\r\nESP32-S3-Zero Motor & Servo Controller Ready.\r\nType 'help' for commands.\r\n> ");

    char line[128];
    size_t n = 0;

    for (;;) {
        uint8_t ch = 0;
        bool has_char = false;

        if (usb_serial_jtag_read_bytes(&ch, 1, 0) > 0) {
            has_char = true;
        } else if (uart_read_bytes(UART_NUM_0, &ch, 1, 0) > 0) {
            has_char = true;
        }

        if (has_char) {
            if (ch == 0x03) {
                n = 0;
                console_print_str("\r\n[Cleared]\r\n> ");
            } else if (ch == '\r' || ch == '\n') {
                console_print_str("\r\n");
                if (n > 0) {
                    line[n] = 0;
                    cmd_post(line, console_reply, NULL);
                    n = 0;
                }
                console_print_str("> ");
            } else if ((ch == 0x08 || ch == 0x7F) && n > 0) {
                n--;
                console_print_str("\b \b");
            } else if (ch >= 0x20 && ch < 0x7F && n < sizeof(line) - 1) {
                line[n++] = (char)ch;
                char echo[2] = {(char)ch, 0};
                console_print_str(echo);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}

extern "C" void app_main(void)
{
    store_init();
    gpiomap_init();

    char name[BLE_NAME_MAX + 1];
    store_get_name(name, sizeof(name));

    servo_init();
    motor_init();
    hid_init(name);       // BLE HID Mouse (USB-Serial-JTAG kept free for Serial REPL)
    cmd_init();
    joy_init();
    ble_link_init(name);  // BLE UART & HID Mouse
    espnow_servo_init();  // ESP-NOW link for Watch

    xTaskCreate(console_task, "console", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "System ready: Serial REPL, BLE, ESP-NOW Watch, Motors, and Servos online.");
}