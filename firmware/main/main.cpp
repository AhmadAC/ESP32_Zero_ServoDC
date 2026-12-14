// ESP32-S3 / ESP32-S3-Zero servo + DC motor + PS2 joystick controller
//  - Web app (BLE UART) re-maps every safe GPIO: DC motors, servos, joystick pins, behaviour, BLE name
//  - Joystick drives a mouse over USB (native USB port) and/or Bluetooth HID, or drives a servo / DC motor
//  - Serial console (UART0) accepts the same text commands (type "help")

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

extern "C" {
#include "ble_link.h"
#include "cmd.h"
#include "gpio_map.h"
#include "hid_mouse.h"
#include "joystick.h"
#include "motor.h"
#include "servo.h"
#include "store.h"
}

static const char *TAG = "MAIN";

static void console_reply(void *ctx, const char *line)
{
    (void)ctx;
    printf("%s\n", line);
}

static void console_task(void *arg)
{
    (void)arg;
    int fd = fileno(stdin);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    char line[128];
    size_t n = 0;
    printf("\nType 'help' for commands.\n> ");
    fflush(stdout);
    for (;;) {
        char ch;
        int len = read(fd, &ch, 1);
        if (len == 1) {
            if (ch == '\r' || ch == '\n') {
                printf("\n");
                if (n) {
                    line[n] = 0;
                    cmd_post(line, console_reply, NULL);
                    n = 0;
                }
                printf("> ");
                fflush(stdout);
            } else if ((ch == 0x08 || ch == 0x7F) && n > 0) {
                n--;
                printf("\b \b");
                fflush(stdout);
            } else if (ch >= 0x20 && ch < 0x7F && n < sizeof(line) - 1) {
                line[n++] = ch;
                putchar(ch);
                fflush(stdout);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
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
    hid_init(name);       // USB mouse (native USB port)
    cmd_init();
    joy_init();           // reads saved pins; idle until a joystick is mapped
    ble_link_init(name);  // BLE: config UART + HID mouse

    xTaskCreate(console_task, "console", 4096, NULL, 2, NULL);
    ESP_LOGI(TAG, "ready - BLE name '%s'", name);
}