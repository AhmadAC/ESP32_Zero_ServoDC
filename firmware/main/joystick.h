#pragma once
// PS2-style analog joystick (VRX, VRY, SW) + 4 extra buttons (K1..K4).
// Every pin is mapped from the web app; what the stick and buttons DO is configurable too.

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JOY_PINS 7   // vrx, vry, sw, k1, k2, k3, k4
#define JOY_BUTTONS 5   // sw, k1..k4

typedef void (*joy_emit_fn)(void *ctx, const char *line);

void joy_init(void);

bool joy_set_pins(const int pins[JOY_PINS], char *err, size_t err_sz);
bool joy_set_opt(const char *key, int val, char *err, size_t err_sz);
bool joy_set_axis(char axis, const char *target, char *err, size_t err_sz);
bool joy_set_action(int button, const char *action, char *err, size_t err_sz);
void joy_recenter(void);

bool joy_active(void);
void joy_dump_pins(joy_emit_fn emit, void *ctx);   // HWPINS:joy=...
void joy_dump(joy_emit_fn emit, void *ctx);        // JOYCFG / JOYACT lines + JOYDONE
void joy_save(void);

#ifdef __cplusplus
}
#endif
