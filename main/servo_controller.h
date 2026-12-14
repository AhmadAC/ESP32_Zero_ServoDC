

// main/servo_controller.h
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SERVO_PIN           GPIO_NUM_4
#define SERVO_MIN_US        500
#define SERVO_MAX_US        2500
#define SERVO_MIN_ANGLE     0
#define SERVO_MAX_ANGLE     135

#define SERVO_MAX_SLOTS     8
#define SERVO_NAME_MAX_LEN  24

#define SERVO_SIDE_CENTER   0
#define SERVO_SIDE_LEFT     1
#define SERVO_SIDE_RIGHT    2

typedef struct {
    bool active;
    int id;
    int gpio;
    int side;       // 0 = Center/All, 1 = Left, 2 = Right
    int angle;      // Logical angle [min_angle..max_angle]
    int trim;       // Mechanical trim [-45..+45]
    int min_angle;  // [0..180]
    int max_angle;  // [0..180]
    bool inverted;  // Mirrors sweep direction
    char name[SERVO_NAME_MAX_LEN];
} servo_slot_t;

bool servo_is_valid_gpio(int gpio);
void servo_controller_init(void);

// Legacy / Master controls (controls all active servo controllers)
void servo_set_angle(int angle);
int servo_get_angle(void);
int servo_get_global_max_angle(void);

// Dynamic multi-servo management
int servo_get_active_count(void);
bool servo_get_slot(int id, servo_slot_t *out_slot);
int servo_add(int gpio, const char *name, int side, int min_ang, int max_ang, bool inverted);
bool servo_remove(int id);
bool servo_update_config(int id, int gpio, const char *name, int side, int min_ang, int max_ang, int trim, bool inverted);

// Individual & Left/Right side control and calibration
bool servo_set_angle_id(int id, int angle);
void servo_set_side_angle(int side, int angle);
bool servo_set_trim(int id, int trim);
void servo_set_side_trim(int side, int trim);
void servo_nudge_side_trim(int side, int delta);

bool servo_save_nvs(void);
void servo_reset_defaults(void);

#ifdef __cplusplus
}
#endif

