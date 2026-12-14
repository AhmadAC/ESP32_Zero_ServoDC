// ESP32-S3-Zero Servo + DC Motor + PS2 Joystick Controller
//  - Web App (BLE UART): Real-time DC Motor & Servo control, GPIO re-mapping, naming
//  - Watch Integration (ESP-NOW): Direct watch-to-board control over 2.4GHz
//  - Joystick Mouse: USB & BLE HID mouse simulation
//  - Serial REPL: UART0 console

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
#include "espnow_servo.h"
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
    hid_init(name);       // USB HID Mouse on native USB port
    cmd_init();
    joy_init();
    ble_link_init(name);  // BLE UART & HID Mouse
    espnow_servo_init();  // ESP-NOW link for Watch

    xTaskCreate(console_task, "console", 4096, NULL, 2, NULL);
    ESP_LOGI(TAG, "System ready: BLE, ESP-NOW Watch, Motors, and Servos online.");
}