#pragma once
// Up to 8 hobby servos (LEDC, 50 Hz). 180-degree positional or 360-degree continuous
// (a servo whose name starts with "c~" is continuous: 90 = stop, 0/180 = full speed).

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SERVO_MAX 8
#define SERVO_NAME_LEN 24

typedef void (*servo_emit_fn)(void *ctx, const char *line);

void servo_init(void);

// Return true on success; on failure `err` holds the reason.
bool servo_add(int gpio, char side, int mn, int mx, bool inv, const char *name,
               int *out_id, char *err, size_t err_sz);
bool servo_cfg(int id, int gpio, char side, int mn, int mx, int trim, bool inv,
               const char *name, char *err, size_t err_sz);
bool servo_del(int id, char *err, size_t err_sz);

bool servo_set(int id, int angle);                 // one servo
void servo_set_master(int angle);                  // every positional servo
void servo_nudge(int delta);
void servo_set_side(char side, int angle);         // side L/R (+ centre servos) or 'C' = all
void servo_side_trim_nudge(char side, int delta);

// Slot and GPIO lookup queries (used by ESP-NOW and CLI)
int servo_find_by_gpio(int gpio);                  // returns slot id (0..7) or -1
int servo_get_gpio(int id);                        // returns GPIO or -1

// 0 = off, 1 = on, 2 = toggle. Returns the new state.
bool servo_autoretract_op(int op);
bool servo_autoretract(void);
int servo_master(void);

// Joystick axis drive: v in -1..1 (stick position). Positional servos integrate, continuous map to speed.
void servo_axis(int id, float v);

void servo_dump(servo_emit_fn emit, void *ctx);    // SRV: lines + SRVDONE
void servo_save(void);

#ifdef __cplusplus
}
#endif