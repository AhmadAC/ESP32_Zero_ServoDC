#pragma once
// Safe-pin table + ownership registry + shared 8-channel LEDC allocator for ESP32-S3.
// A pin is "usable" only if it is not a strapping pin, not used by USB / console /
// flash / PSRAM. Only usable pins can ever be assigned from the web app.

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GPM_PIN_COUNT 49
#define GPM_LEDC_CH_COUNT 8

typedef enum {
    GPM_OWNER_NONE = 0,
    GPM_OWNER_SERVO = 1,
    GPM_OWNER_JOY = 2,
    GPM_OWNER_MOTOR = 3,
} gpm_owner_t;

typedef void (*gpm_emit_fn)(void *ctx, const char *line);

void gpiomap_init(void);

bool gpiomap_is_safe(int pin);
bool gpiomap_is_adc(int pin);                 // ADC1 capable (analog joystick axes)
const char *gpiomap_bad_reason(int pin);      // NULL when the pin is usable
const char *gpiomap_note(int pin);            // optional caution text for a usable pin

// Can `pin` be given to owner (kind, idx)?  Writes a human readable reason into err.
bool gpiomap_can_use(int pin, gpm_owner_t kind, int idx, bool need_adc, char *err, size_t err_sz);
void gpiomap_claim(int pin, gpm_owner_t kind, int idx, const char *label);
void gpiomap_release(int pin);
void gpiomap_release_kind(gpm_owner_t kind);          // release every pin owned by that kind
void gpiomap_release_owner(gpm_owner_t kind, int idx); // release every pin owned by one slot

// Shared LEDC PWM channel allocator (ESP32-S3 has 8 low-speed channels: 0..7)
int gpiomap_alloc_ledc(void);
void gpiomap_free_ledc(int ch);

// Emits PINS:/PINBAD:/PINNOTE:/PINSDONE lines for the web app.
void gpiomap_emit(gpm_emit_fn emit, void *ctx);

#ifdef __cplusplus
}
#endif