#include "gpio_map.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"

// ---------------------------------------------------------------------------
// Pins that must NOT be offered for re-programming on ESP32-S3 boards
// (ESP32-S3-Zero / YD-ESP32-S3 / ESP32-S3-WROOM-1 style modules).
// ---------------------------------------------------------------------------
typedef struct {
    int8_t first;
    int8_t last;
    const char *reason;
} bad_range_t;

static const bad_range_t BAD_RANGES[] = {
    {0, 0, "strapping pin (BOOT button)"},
    {3, 3, "strapping pin (JTAG source)"},
    {19, 20, "native USB D-/D+ (used for USB port)"},
    {22, 25, "does not exist on ESP32-S3"},
    {26, 32, "internal SPI flash"},
    {33, 37, "octal flash / PSRAM / not exposed on ESP32-S3-Zero"},
    {43, 44, "UART0 TX/RX (serial console)"},
    {45, 45, "strapping pin (VDD_SPI voltage)"},
    {46, 46, "strapping pin (boot log / ROM print)"},
};

typedef struct {
    int8_t pin;
    const char *note;
} note_t;

static const note_t NOTES[] = {
    {21, "on-board WS2812 RGB LED on ESP32-S3-Zero"},
    {47, "bottom pad on ESP32-S3-Zero"},
    {48, "on-board RGB LED on YD-ESP32-S3 (bottom pad on Zero)"},
};

static uint8_t s_owner_kind[GPM_PIN_COUNT];
static int8_t s_owner_idx[GPM_PIN_COUNT];
static char s_owner_label[GPM_PIN_COUNT][14];
static bool s_ledc_used[GPM_LEDC_CH_COUNT];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

void gpiomap_init(void)
{
    memset(s_owner_kind, 0, sizeof(s_owner_kind));
    memset(s_owner_idx, 0, sizeof(s_owner_idx));
    memset(s_owner_label, 0, sizeof(s_owner_label));
    memset(s_ledc_used, 0, sizeof(s_ledc_used));
}

const char *gpiomap_bad_reason(int pin)
{
    if (pin < 0 || pin >= GPM_PIN_COUNT) {
        return "pin number out of range";
    }
    for (size_t i = 0; i < sizeof(BAD_RANGES) / sizeof(BAD_RANGES[0]); i++) {
        if (pin >= BAD_RANGES[i].first && pin <= BAD_RANGES[i].last) {
            return BAD_RANGES[i].reason;
        }
    }
    return NULL;
}

bool gpiomap_is_safe(int pin)
{
    return gpiomap_bad_reason(pin) == NULL;
}

bool gpiomap_is_adc(int pin)
{
    // ESP32-S3: ADC1 channels 0..9 are GPIO1..GPIO10 (GPIO3 is blocked above).
    return gpiomap_is_safe(pin) && pin >= 1 && pin <= 10;
}

const char *gpiomap_note(int pin)
{
    for (size_t i = 0; i < sizeof(NOTES) / sizeof(NOTES[0]); i++) {
        if (NOTES[i].pin == pin) {
            return NOTES[i].note;
        }
    }
    return NULL;
}

bool gpiomap_can_use(int pin, gpm_owner_t kind, int idx, bool need_adc, char *err, size_t err_sz)
{
    const char *bad = gpiomap_bad_reason(pin);
    if (bad) {
        if (err) snprintf(err, err_sz, "GPIO %d not allowed: %s", pin, bad);
        return false;
    }
    if (need_adc && !gpiomap_is_adc(pin)) {
        if (err) snprintf(err, err_sz, "GPIO %d has no ADC1 - analog axes need GPIO 1-10", pin);
        return false;
    }
    bool ok = true;
    char who[14] = {0};
    portENTER_CRITICAL(&s_mux);
    if (s_owner_kind[pin] != GPM_OWNER_NONE &&
        !(s_owner_kind[pin] == kind && s_owner_idx[pin] == idx)) {
        ok = false;
        strlcpy(who, s_owner_label[pin], sizeof(who));
    }
    portEXIT_CRITICAL(&s_mux);
    if (!ok) {
        if (err) snprintf(err, err_sz, "GPIO %d already used by %s", pin, who);
        return false;
    }
    return true;
}

void gpiomap_claim(int pin, gpm_owner_t kind, int idx, const char *label)
{
    if (pin < 0 || pin >= GPM_PIN_COUNT) return;
    portENTER_CRITICAL(&s_mux);
    s_owner_kind[pin] = (uint8_t)kind;
    s_owner_idx[pin] = (int8_t)idx;
    strlcpy(s_owner_label[pin], label ? label : "?", sizeof(s_owner_label[pin]));
    portEXIT_CRITICAL(&s_mux);
}

void gpiomap_release(int pin)
{
    if (pin < 0 || pin >= GPM_PIN_COUNT) return;
    portENTER_CRITICAL(&s_mux);
    s_owner_kind[pin] = GPM_OWNER_NONE;
    s_owner_idx[pin] = 0;
    s_owner_label[pin][0] = 0;
    portEXIT_CRITICAL(&s_mux);
}

void gpiomap_release_kind(gpm_owner_t kind)
{
    portENTER_CRITICAL(&s_mux);
    for (int p = 0; p < GPM_PIN_COUNT; p++) {
        if (s_owner_kind[p] == kind) {
            s_owner_kind[p] = GPM_OWNER_NONE;
            s_owner_idx[p] = 0;
            s_owner_label[p][0] = 0;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

void gpiomap_release_owner(gpm_owner_t kind, int idx)
{
    portENTER_CRITICAL(&s_mux);
    for (int p = 0; p < GPM_PIN_COUNT; p++) {
        if (s_owner_kind[p] == kind && s_owner_idx[p] == idx) {
            s_owner_kind[p] = GPM_OWNER_NONE;
            s_owner_idx[p] = 0;
            s_owner_label[p][0] = 0;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

int gpiomap_alloc_ledc(void)
{
    int ch = -1;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < GPM_LEDC_CH_COUNT; i++) {
        if (!s_ledc_used[i]) {
            s_ledc_used[i] = true;
            ch = i;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return ch;
}

void gpiomap_free_ledc(int ch)
{
    if (ch < 0 || ch >= GPM_LEDC_CH_COUNT) return;
    portENTER_CRITICAL(&s_mux);
    s_ledc_used[ch] = false;
    portEXIT_CRITICAL(&s_mux);
}

void gpiomap_emit(gpm_emit_fn emit, void *ctx)
{
    char line[160];
    size_t n;

    n = (size_t)snprintf(line, sizeof(line), "PINS:ok=");
    bool first = true;
    for (int p = 0; p < GPM_PIN_COUNT; p++) {
        if (!gpiomap_is_safe(p)) continue;
        n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%d", first ? "" : ",", p);
        first = false;
    }
    emit(ctx, line);

    n = (size_t)snprintf(line, sizeof(line), "PINS:adc=");
    first = true;
    for (int p = 0; p < GPM_PIN_COUNT; p++) {
        if (!gpiomap_is_adc(p)) continue;
        n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%d", first ? "" : ",", p);
        first = false;
    }
    emit(ctx, line);

    for (size_t i = 0; i < sizeof(BAD_RANGES) / sizeof(BAD_RANGES[0]); i++) {
        if (BAD_RANGES[i].first == BAD_RANGES[i].last) {
            snprintf(line, sizeof(line), "PINBAD:%d|%s", BAD_RANGES[i].first, BAD_RANGES[i].reason);
        } else {
            snprintf(line, sizeof(line), "PINBAD:%d-%d|%s", BAD_RANGES[i].first, BAD_RANGES[i].last,
                     BAD_RANGES[i].reason);
        }
        emit(ctx, line);
    }
    for (size_t i = 0; i < sizeof(NOTES) / sizeof(NOTES[0]); i++) {
        snprintf(line, sizeof(line), "PINNOTE:%d|%s", NOTES[i].pin, NOTES[i].note);
        emit(ctx, line);
    }
    emit(ctx, "PINSDONE");
}