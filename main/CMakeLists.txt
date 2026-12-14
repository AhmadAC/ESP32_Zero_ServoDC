idf_component_register(
    SRCS
        "main.cpp"
        "servo_controller.cpp"
        "command_processor.cpp"
        "wifi_manager.cpp"
        "console_serial.cpp"
        "web_server.cpp"
        "ble_server.cpp"
        "joystick.cpp"
        "espnow_servo.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_http_server esp_wifi esp_netif nvs_flash driver esp_timer lwip bt esp_adc
    EMBED_FILES "web_ui.html"
)