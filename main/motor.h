#pragma once
// Up to 6 DC motor drivers (LEDC 20 kHz PWM).
// Supported driver wiring modes:
//   2pin     : IN1 (PWM) + IN2 (PWM)      -> Active-HIGH (DRV8833, MX1508, BTS7960)
//   2pin_inv : IN1 (PWM) + IN2 (PWM)      -> Active-LOW (L9110S, Opto-isolated, P-FET, Stop=3.3V)
//   3pin     : IN1 + IN2 + PWM (ENA)      -> L298N, TB6612FNG
//   dirpwm   : DIR (IN1) + PWM            -> Cytron MD10C/MD13S, Pololu

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOTOR_MAX 6
#define MOTOR_NAME_LEN 24

typedef enum {
    MOTOR_MODE_2PIN = 0,
    MOTOR_MODE_3PIN = 1,
    MOTOR_MODE_DIRPWM = 2,
    MOTOR_MODE_2PIN_INV = 3,
} motor_mode_t;

typedef void (*motor_emit_fn)(void *ctx, const char *line);

void motor_init(void);

// inv parameter: bit 0 = invert direction (swap FWD/REV), bit 1 = invert PWM polarity (active-low)
bool motor_add(const char *mode_str, int in1, int in2, int pwm, int inv, const char *name,
               int *out_id, char *err, size_t err_sz);
bool motor_cfg(int id, const char *mode_str, int in1, int in2, int pwm, int inv, const char *name,
               char *err, size_t err_sz);
bool motor_rename(int id, const char *name, char *err, size_t err_sz);
bool motor_del(int id, char *err, size_t err_sz);

int  motor_first_active(void);             // lowest active motor slot, or -1 (used by the ESP-NOW watch link)
bool motor_set_speed(int id, int speed);   // speed in -100..100 (negative=reverse, 0=stop, positive=forward)
void motor_stop_all(void);
void motor_axis(int id, float v);          // v in -1.0..1.0 from joystick axis

void motor_dump(motor_emit_fn emit, void *ctx);   // MTR: lines + MTRDONE
void motor_save(void);

#ifdef __cplusplus
}
#endif