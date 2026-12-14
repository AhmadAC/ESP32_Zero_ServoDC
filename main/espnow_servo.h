// main/espnow_servo.h
//
// ESP-NOW receiver for the watch "Servo" app. The watch finds this board by itself (it broadcasts a
// DISCOVER packet while hopping through the Wi-Fi channels; this board answers) and then drives one servo
// slot named "Watch": angle 0..180 and the GPIO it is attached to.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Call after wifi_manager_init() (the SoftAP must be running: ESP-NOW rides on its channel).
void espnow_servo_init(void);

#ifdef __cplusplus
}
#endif
