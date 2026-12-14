#include "cmd.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

#include "ble_link.h"
#include "gpio_map.h"
#include "hid_mouse.h"
#include "joystick.h"
#include "motor.h"
#include "servo.h"
#include "store.h"

static const char *TAG = "CMD";

#define CMD_LINE_MAX 128

typedef struct {
    cmd_reply_fn fn;
    void *ctx;
    char line[CMD_LINE_MAX];
} cmd_msg_t;

static QueueHandle_t s_queue;

// ---- reply helpers -------------------------------------------------------------------
typedef struct {
    cmd_reply_fn fn;
    void *ctx;
} rep_t;

static void emit_cb(void *ctx, const char *line)
{
    const rep_t *r = (const rep_t *)ctx;
    if (r->fn) r->fn(r->ctx, line);
}

static void replyf(const rep_t *r, const char *fmt, ...)
{
    if (!r->fn) return;
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    r->fn(r->ctx, buf);
}

static void reply_err(const rep_t *r, const char *msg)
{
    replyf(r, "ERR:%s", msg);
}

// ---- tokenizer -----------------------------------------------------------------------------
static char *tok(char **pp)
{
    char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *pp = p; return NULL; }
    char *s = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = 0;
    *pp = p;
    return s;
}

static char *rest(char *p)
{
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = 0;
    return p;
}

static bool to_int(const char *s, int *out)
{
    if (!s || !*s) return false;
    char *end;
    long v = strtol(s, &end, 10);
    if (*end) return false;
    *out = (int)v;
    return true;
}

// ---- status -------------------------------------------------------------------------------------
static void send_status(const rep_t *r)
{
    replyf(r, "STATUS:angle=%d,retract=%d,usb=%d,blehid=%d,joy=%d", servo_master(), servo_autoretract() ? 1 : 0,
           hid_usb_mounted() ? 1 : 0, hid_ble_connected() ? 1 : 0, joy_active() ? 1 : 0);
}

static void send_help(const rep_t *r)
{
    replyf(r, "HELP: <0-180> | nudge N | autoretract on/off/toggle | srv ID ANGLE | srv_side L/R/C ANGLE");
    replyf(r, "HELP: srv_add GPIO SIDE MIN MAX INV NAME | srv_cfg ID GPIO SIDE MIN MAX TRIM INV NAME | srv_del ID");
    replyf(r, "HELP: mtr_add MODE IN1 IN2 PWM INV NAME | mtr_cfg ID MODE IN1 IN2 PWM INV NAME | mtr_name ID NAME");
    replyf(r, "HELP: mtr_del ID | mtr ID <-100..100> | mtr_stop | getmotors");
    replyf(r, "HELP: getservos | getpins | gethw | getjoy | status | srv_cal_save | bootloader | reboot");
    replyf(r, "HELP: setpins joy VRX VRY SW K1 K2 K3 K4 (-1 = unused) | joycfg key=val ... | joyaxis x|y TARGET");
    replyf(r, "HELP: joyact sw|k1..k4 ACTION | joycal | getname | setname NAME | clearbonds");
}

// ---- command handlers ---------------------------------------------------------------------------
static void do_setpins(char *p, const rep_t *r)
{
    char *kind = tok(&p);
    if (!kind || strcmp(kind, "joy") != 0) { reply_err(r, "usage: setpins joy VRX VRY SW K1 K2 K3 K4"); return; }
    int pins[JOY_PINS];
    for (int i = 0; i < JOY_PINS; i++) {
        char *t = tok(&p);
        if (!t || !to_int(t, &pins[i])) { reply_err(r, "setpins needs 7 numbers (-1 = unused)"); return; }
        if (pins[i] < -1) pins[i] = -1;
    }
    char err[96];
    if (joy_set_pins(pins, err, sizeof(err))) {
        replyf(r, "OK:setpins");
    } else {
        reply_err(r, err);
    }
    joy_dump_pins(emit_cb, (void *)r);
}

static void do_joycfg(char *p, const rep_t *r)
{
    char *t;
    char err[96];
    bool all_ok = true;
    while ((t = tok(&p)) != NULL) {
        char *eq = strchr(t, '=');
        int v;
        if (!eq || !to_int(eq + 1, &v)) { reply_err(r, "joycfg syntax: key=value"); all_ok = false; continue; }
        *eq = 0;
        if (!joy_set_opt(t, v, err, sizeof(err))) { reply_err(r, err); all_ok = false; }
    }
    if (all_ok) replyf(r, "OK:joycfg");
}

static int button_index(const char *s)
{
    if (!strcmp(s, "sw")) return 0;
    if (!strcmp(s, "k1")) return 1;
    if (!strcmp(s, "k2")) return 2;
    if (!strcmp(s, "k3")) return 3;
    if (!strcmp(s, "k4")) return 4;
    return -1;
}

static void do_srv_add(char *p, const rep_t *r)
{
    int gpio, mn, mx, inv;
    char *tg = tok(&p), *ts = tok(&p), *tmin = tok(&p), *tmax = tok(&p), *tinv = tok(&p);
    if (!tg || !ts || !tmin || !tmax || !tinv || !to_int(tg, &gpio) || !to_int(tmin, &mn) ||
        !to_int(tmax, &mx) || !to_int(tinv, &inv)) {
        reply_err(r, "usage: srv_add GPIO SIDE MIN MAX INV NAME");
        return;
    }
    char *name = rest(p);
    char err[96];
    int id = -1;
    if (servo_add(gpio, ts[0], mn, mx, inv != 0, name, &id, err, sizeof(err))) {
        replyf(r, "OK:srv_add id=%d", id);
    } else {
        reply_err(r, err);
    }
}

static void do_srv_cfg(char *p, const rep_t *r)
{
    int id, gpio, mn, mx, trim, inv;
    char *tid = tok(&p), *tg = tok(&p), *ts = tok(&p), *tmin = tok(&p), *tmax = tok(&p), *ttrim = tok(&p),
         *tinv = tok(&p);
    if (!tid || !tg || !ts || !tmin || !tmax || !ttrim || !tinv || !to_int(tid, &id) || !to_int(tg, &gpio) ||
        !to_int(tmin, &mn) || !to_int(tmax, &mx) || !to_int(ttrim, &trim) || !to_int(tinv, &inv)) {
        reply_err(r, "usage: srv_cfg ID GPIO SIDE MIN MAX TRIM INV NAME");
        return;
    }
    char *name = rest(p);
    char err[96];
    if (!servo_cfg(id, gpio, ts[0], mn, mx, trim, inv != 0, name, err, sizeof(err))) reply_err(r, err);
}

static void do_mtr_add(char *p, const rep_t *r)
{
    int in1, in2, pwm, inv;
    char *tmode = tok(&p), *tin1 = tok(&p), *tin2 = tok(&p), *tpwm = tok(&p), *tinv = tok(&p);
    if (!tmode || !tin1 || !tin2 || !tpwm || !tinv || !to_int(tin1, &in1) ||
        !to_int(tin2, &in2) || !to_int(tpwm, &pwm) || !to_int(tinv, &inv)) {
        reply_err(r, "usage: mtr_add MODE IN1 IN2 PWM INV NAME");
        return;
    }
    char *name = rest(p);
    char err[96];
    int id = -1;
    if (motor_add(tmode, in1, in2, pwm, inv, name, &id, err, sizeof(err))) {
        replyf(r, "OK:mtr_add id=%d", id);
    } else {
        reply_err(r, err);
    }
}

static void do_mtr_cfg(char *p, const rep_t *r)
{
    int id, in1, in2, pwm, inv;
    char *tid = tok(&p), *tmode = tok(&p), *tin1 = tok(&p), *tin2 = tok(&p), *tpwm = tok(&p), *tinv = tok(&p);
    if (!tid || !tmode || !tin1 || !tin2 || !tpwm || !tinv || !to_int(tid, &id) ||
        !to_int(tin1, &in1) || !to_int(tin2, &in2) || !to_int(tpwm, &pwm) || !to_int(tinv, &inv)) {
        reply_err(r, "usage: mtr_cfg ID MODE IN1 IN2 PWM INV NAME");
        return;
    }
    char *name = rest(p);
    char err[96];
    if (motor_cfg(id, tmode, in1, in2, pwm, inv, name, err, sizeof(err))) {
        replyf(r, "OK:mtr_cfg");
    } else {
        reply_err(r, err);
    }
}

static void do_mtr_name(char *p, const rep_t *r)
{
    int id;
    char *tid = tok(&p);
    if (!tid || !to_int(tid, &id)) {
        reply_err(r, "usage: mtr_name ID NAME");
        return;
    }
    char *name = rest(p);
    char err[96];
    if (motor_rename(id, name, err, sizeof(err))) {
        replyf(r, "OK:mtr_name");
    } else {
        reply_err(r, err);
    }
}

static void do_setname(char *p, const rep_t *r)
{
    char *name = rest(p);
    size_t n = strlen(name);
    if (n < 1 || n > BLE_NAME_MAX) { reply_err(r, "name must be 1-24 characters"); return; }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)name[i] < 0x20 || (unsigned char)name[i] > 0x7E) {
            reply_err(r, "name may only contain printable ASCII");
            return;
        }
    }
    store_set_name(name);
    ble_link_set_name(name);
    replyf(r, "BLENAME:%s", name);
    replyf(r, "OK:setname (re-pair PCs that show the old name)");
}

static void execute(char *line, const rep_t *r)
{
    char *p = rest(line);
    if (!*p) return;

    // bare number = master angle
    int num;
    if (to_int(p, &num)) {
        servo_set_master(num);
        return;
    }

    char *c = tok(&p);
    if (!c) return;

    if (!strcmp(c, "angle")) {
        char *a = tok(&p);
        if (a && to_int(a, &num)) servo_set_master(num);
        else reply_err(r, "usage: angle 0-180");
    } else if (!strcmp(c, "nudge")) {
        char *a = tok(&p);
        if (a && to_int(a, &num)) { servo_nudge(num); send_status(r); }
        else reply_err(r, "usage: nudge +-N");
    } else if (!strcmp(c, "autoretract")) {
        char *a = tok(&p);
        int op = 2;
        if (a && !strcmp(a, "on")) op = 1;
        else if (a && !strcmp(a, "off")) op = 0;
        servo_autoretract_op(op);
        send_status(r);
    } else if (!strcmp(c, "srv")) {
        char *a = tok(&p), *b = tok(&p);
        int id, ang;
        if (a && b && to_int(a, &id) && to_int(b, &ang)) {
            if (!servo_set(id, ang)) reply_err(r, "no such servo");
        } else reply_err(r, "usage: srv ID ANGLE");
    } else if (!strcmp(c, "srv_side")) {
        char *s = tok(&p), *b = tok(&p);
        int ang;
        if (s && b && to_int(b, &ang)) servo_set_side(s[0], ang);
        else reply_err(r, "usage: srv_side L|R|C ANGLE");
    } else if (!strcmp(c, "side_trim_nudge")) {
        char *s = tok(&p), *b = tok(&p);
        int d;
        if (s && b && to_int(b, &d)) servo_side_trim_nudge(s[0], d);
        else reply_err(r, "usage: side_trim_nudge L|R DELTA");
    } else if (!strcmp(c, "srv_add")) {
        do_srv_add(p, r);
    } else if (!strcmp(c, "srv_cfg")) {
        do_srv_cfg(p, r);
    } else if (!strcmp(c, "srv_del")) {
        char *a = tok(&p);
        int id;
        char err[96];
        if (a && to_int(a, &id)) {
            if (servo_del(id, err, sizeof(err))) replyf(r, "OK:srv_del"); else reply_err(r, err);
        } else reply_err(r, "usage: srv_del ID");
    } else if (!strcmp(c, "mtr_add")) {
        do_mtr_add(p, r);
    } else if (!strcmp(c, "mtr_cfg")) {
        do_mtr_cfg(p, r);
    } else if (!strcmp(c, "mtr_name")) {
        do_mtr_name(p, r);
    } else if (!strcmp(c, "mtr_del")) {
        char *a = tok(&p);
        int id;
        char err[96];
        if (a && to_int(a, &id)) {
            if (motor_del(id, err, sizeof(err))) replyf(r, "OK:mtr_del"); else reply_err(r, err);
        } else reply_err(r, "usage: mtr_del ID");
    } else if (!strcmp(c, "mtr")) {
        char *a = tok(&p), *b = tok(&p);
        int id, spd;
        if (a && b && to_int(a, &id) && to_int(b, &spd)) {
            if (!motor_set_speed(id, spd)) reply_err(r, "no such motor");
        } else reply_err(r, "usage: mtr ID <-100..100>");
    } else if (!strcmp(c, "mtr_stop")) {
        motor_stop_all();
        replyf(r, "OK:mtr_stop");
    } else if (!strcmp(c, "getmotors")) {
        motor_dump(emit_cb, (void *)r);
    } else if (!strcmp(c, "srv_cal_save")) {
        store_save_all_now();
        replyf(r, "OK:saved");
    } else if (!strcmp(c, "getservos")) {
        servo_dump(emit_cb, (void *)r);
    } else if (!strcmp(c, "getpins")) {
        gpiomap_emit(emit_cb, (void *)r);
    } else if (!strcmp(c, "gethw")) {
        joy_dump_pins(emit_cb, (void *)r);
    } else if (!strcmp(c, "getjoy")) {
        joy_dump(emit_cb, (void *)r);
    } else if (!strcmp(c, "setpins")) {
        do_setpins(p, r);
    } else if (!strcmp(c, "joycfg")) {
        do_joycfg(p, r);
    } else if (!strcmp(c, "joyaxis")) {
        char *ax = tok(&p), *tg = tok(&p);
        char err[96];
        if (ax && tg && (ax[0] == 'x' || ax[0] == 'y')) {
            if (joy_set_axis(ax[0], tg, err, sizeof(err))) replyf(r, "OK:joyaxis"); else reply_err(r, err);
        } else reply_err(r, "usage: joyaxis x|y TARGET");
    } else if (!strcmp(c, "joyact")) {
        char *b = tok(&p);
        int bi = b ? button_index(b) : -1;
        char *act = rest(p);
        char err[96];
        if (bi >= 0 && *act) {
            if (joy_set_action(bi, act, err, sizeof(err))) replyf(r, "OK:joyact"); else reply_err(r, err);
        } else reply_err(r, "usage: joyact sw|k1|k2|k3|k4 ACTION");
    } else if (!strcmp(c, "joycal")) {
        joy_recenter();
        replyf(r, "OK:joycal (leave the stick untouched)");
    } else if (!strcmp(c, "status")) {
        send_status(r);
    } else if (!strcmp(c, "getname")) {
        replyf(r, "BLENAME:%s", ble_link_get_name());
    } else if (!strcmp(c, "setname")) {
        do_setname(p, r);
    } else if (!strcmp(c, "clearbonds")) {
        ble_link_clear_bonds();
        replyf(r, "OK:all Bluetooth pairings deleted");
    } else if (!strcmp(c, "help")) {
        send_help(r);
    } else if (!strcmp(c, "bootloader") || !strcmp(c, "bootrom")) {
        replyf(r, "OK:entering USB download mode (unplug/replug USB after flashing)");
        motor_stop_all();
        store_save_all_now();
        vTaskDelay(pdMS_TO_TICKS(250));
        REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
        esp_restart();
    } else if (!strcmp(c, "reboot")) {
        replyf(r, "OK:rebooting");
        store_save_all_now();
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else {
        replyf(r, "ERR:unknown command '%s' (try help)", c);
    }
}

static void cmd_task(void *arg)
{
    (void)arg;
    cmd_msg_t m;
    for (;;) {
        if (xQueueReceive(s_queue, &m, portMAX_DELAY) != pdTRUE) continue;
        rep_t r = {.fn = m.fn, .ctx = m.ctx};
        execute(m.line, &r);
    }
}

bool cmd_post(const char *line, cmd_reply_fn fn, void *ctx)
{
    if (!s_queue || !line) return false;
    cmd_msg_t m;
    m.fn = fn;
    m.ctx = ctx;
    strlcpy(m.line, line, sizeof(m.line));
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropped: %s", line);
        return false;
    }
    return true;
}

void cmd_init(void)
{
    s_queue = xQueueCreate(24, sizeof(cmd_msg_t));
    xTaskCreate(cmd_task, "cmd", 5120, NULL, 5, NULL);
}