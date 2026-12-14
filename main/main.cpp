#include "esp_system.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "servo_controller.h"
#include "joystick.h"
#include "ble_server.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "console_serial.h"
#include "command_processor.h"
#include "espnow_servo.h"

static const char *TAG = "APP_MAIN";

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "Booting ESP32-S3 Multi-Servo & Joystick Controller...");

    // 1. Flash Storage (NVS)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 2. Servo Actuators (LEDC PWM Multi-Channel Subsystem)
    servo_controller_init();

    // 3. Command Processor Subsystem
    command_processor_init();

    // 4. Wi-Fi Soft-AP & Captive DNS (UDP 53)
    wifi_manager_init();

    // 4b. ESP-NOW receiver for the watch Servo app (rides on the SoftAP channel)
    espnow_servo_init();

    // 5. PS2 Analog Joystick & Hardware Button Subsystem
    joystick_init();

    // 6. HTTP Web Server & REST API
    web_server_init();

    // 7. Bluetooth Low Energy NUS Engine
    ble_server_init(command_on_ble_received);

    // 8. Serial Console (UART0 & Native USB-Serial-JTAG REPL)
    console_serial_init();

    ESP_LOGI(TAG, "Servo controller and joystick subsystems ready.");
}