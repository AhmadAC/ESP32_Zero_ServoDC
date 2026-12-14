idf_component_register(
    SRCS "main.cpp" "gpio_map.c" "store.c" "servo.c" "motor.c" "joystick.c" "hid_mouse.c" "ble_link.c" "cmd.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash driver esp_adc esp_timer bt
)