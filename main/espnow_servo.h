#pragma once
// ESP-NOW link for the EspWatch / Watch Servo App.
// Listens for 'W','S' broadcast discovery from the watch on channel 1,
// responds with unicast status packets, and processes live angle/pin commands.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void espnow_servo_init(void);

#ifdef __cplusplus
}
#endif