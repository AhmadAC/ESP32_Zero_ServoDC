#include "command_processor.h"
#include "servo_controller.h"
#include "ble_server.h"
#include "joystick.h"
#include "console_serial.h"
#include "esp_system.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static const char *TAG = "CMD_PROC";

static bool s_auto_retract_enabled = true;

static int parse_side_char(const char *s) {
    if (!s || !s[0]) return SERVO_SIDE_CENTER;
    char c = (char)toupper((unsigned char)s[0]);
    if (c == 'L' || c == '1') return SERVO_SIDE_LEFT;
    if (c == 'R' || c == '2') return SERVO_SIDE_RIGHT;
    return SERVO_SIDE_CENTER;
}

static char side_to_char(int side) {
    if (side == SERVO_SIDE_LEFT) return 'L';
    if (side == SERVO_SIDE_RIGHT) return 'R';
    return 'C';
}

static void format_servo_line(const servo_slot_t *slot, char *buf, size_t len) {
    snprintf(buf, len, "SRV:%d,%d,%d,%c,%d,%d,%d,%d,%d,%s\n",
             slot->id, slot->active ? 1 : 0, slot->gpio, side_to_char(slot->side),
             slot->angle, slot->trim, slot->min_angle, slot->max_angle,
             slot->inverted ? 1 : 0, slot->name);
}

void command_processor_init(void) {
    s_auto_retract_enabled = true;

    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        uint8_t val = 1;
        if (nvs_get_u8(handle, "auto_retract", &val) == ESP_OK) {
            s_auto_retract_enabled = (val != 0);
        }
        nvs_close(handle);
    }

    ESP_LOGI(TAG, "Command Processor Initialized (Auto-Retract: %s, Active Servos: %d)",
             s_auto_retract_enabled ? "ON" : "OFF", servo_get_active_count());
}

void command_set_auto_retract(bool enable) {
    s_auto_retract_enabled = enable;
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u8(handle, "auto_retract", enable ? 1 : 0);
        nvs_commit(handle);
        nvs_close(handle);
    }

    char ble_resp[32];
    snprintf(ble_resp, sizeof(ble_resp), "AUTORETRACT:%s\n", enable ? "ON" : "OFF");
    ble_server_send_notify(ble_resp);

    command_notify_status();
    ESP_LOGI(TAG, "Auto-Retract set to %s", enable ? "ON" : "OFF");
}

bool command_get_auto_retract(void) {
    return s_auto_retract_enabled;
}

void command_notify_status(void) {
    if (!ble_server_is_connected()) return;

    char status_str[128];
    snprintf(status_str, sizeof(status_str),
             "STATUS:angle=%d,retract=%d,servos=%d\n",
             servo_get_angle(), s_auto_retract_enabled ? 1 : 0, servo_get_active_count());
    ble_server_send_notify(status_str);
}

void command_notify_servos(void) {
    if (!ble_server_is_connected()) return;
    servo_slot_t slot;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (servo_get_slot(i, &slot) && slot.active) {
            char line[96];
            format_servo_line(&slot, line, sizeof(line));
            ble_server_send_notify(line);
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    ble_server_send_notify("SRVDONE\n");
}

void command_notify_hw_pins(void) {
    if (!ble_server_is_connected()) return;

    int vrx = 1, vry = 2, sw = 3, k1 = 5, k2 = 6, k3 = 7, k4 = 8;
    joystick_get_pins(&vrx, &vry, &sw, &k1, &k2, &k3, &k4);

    char msg[128];
    snprintf(msg, sizeof(msg),
             "HWPINS:joy=%d,%d,%d,%d,%d,%d,%d\n",
             vrx, vry, sw, k1, k2, k3, k4);
    ble_server_send_notify(msg);
}

void command_notify_ble_name(void) {
    if (!ble_server_is_connected()) return;

    char msg[64];
    snprintf(msg, sizeof(msg), "BLENAME:%s\n", ble_server_get_name());
    ble_server_send_notify(msg);
}

void command_process(const char *cmd_line, command_print_fn_t print_fn) {
    if (!cmd_line || !print_fn) return;

    const char *p = cmd_line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return;

    // Query BLE advertising name
    if (strcmp(p, "getname") == 0 || strcmp(p, "blename") == 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "BLENAME:%s\n", ble_server_get_name());
        print_fn(msg);
        return;
    }

    // Rename BLE advertising name: "setname <name>" or "blename <name>"
    if (strncmp(p, "setname ", 8) == 0 || strncmp(p, "blename ", 8) == 0) {
        const char *arg = p + 8;
        if (ble_server_set_name(arg)) {
            char msg[96];
            snprintf(msg, sizeof(msg), ">> BLE advertising name set to '%s'.\n", ble_server_get_name());
            print_fn(msg);
            command_notify_ble_name();
        } else {
            print_fn(">> Error: BLE name must be 1 to 24 printable ASCII characters.\n");
        }
        return;
    }

    // Direct angle (e.g. "90")
    bool is_numeric = true;
    int p_len = (int)strlen(p);
    for (int j = 0; j < p_len; j++) {
        if (!isdigit((unsigned char)p[j])) {
            is_numeric = false;
            break;
        }
    }

    if (is_numeric) {
        int req_angle = atoi(p);
        if (req_angle >= 0 && req_angle <= 180) {
            servo_set_angle(req_angle);
            int actual = servo_get_angle();
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Servo(s) moved to %d deg\n", actual);
            print_fn(msg);
            command_notify_status();
        } else {
            print_fn(">> Error: Angle must be between 0 and 180 degrees.\n");
        }
        return;
    }

    // Relative nudging
    if (strncmp(p, "nudge ", 6) == 0 ||
        ((p[0] == '+' || p[0] == '-') && isdigit((unsigned char)p[1]))) {
        int delta = (strncmp(p, "nudge ", 6) == 0) ? atoi(p + 6) : atoi(p);
        int max_a = servo_get_global_max_angle();
        int target = servo_get_angle() + delta;
        if (target < SERVO_MIN_ANGLE) target = SERVO_MIN_ANGLE;
        if (target > max_a) target = max_a;
        servo_set_angle(target);
        char msg[64];
        snprintf(msg, sizeof(msg), ">> Servo nudged by %+d -> %d deg\n", delta, servo_get_angle());
        print_fn(msg);
        command_notify_status();
        return;
    }

    // Auto-retract toggle
    if (strncmp(p, "autoretract", 11) == 0) {
        const char *arg = p + 11;
        while (*arg == ' ') arg++;
        if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0 || strcmp(arg, "true") == 0) {
            command_set_auto_retract(true);
            print_fn(">> Auto-Retract: ON\n");
            return;
        } else if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0 || strcmp(arg, "false") == 0) {
            command_set_auto_retract(false);
            print_fn(">> Auto-Retract: OFF\n");
            return;
        } else if (strcmp(arg, "toggle") == 0) {
            command_set_auto_retract(!s_auto_retract_enabled);
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Auto-Retract toggled to: %s\n",
                     s_auto_retract_enabled ? "ON" : "OFF");
            print_fn(msg);
            return;
        } else {
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Auto-Retract currently: %s\n",
                     s_auto_retract_enabled ? "ON" : "OFF");
            print_fn(msg);
            return;
        }
    }

    // Multi-Servo: List all active servo controllers
    if (strcmp(p, "getservos") == 0 || strcmp(p, "servos") == 0) {
        servo_slot_t slot;
        for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
            if (servo_get_slot(i, &slot) && slot.active) {
                char line[96];
                format_servo_line(&slot, line, sizeof(line));
                print_fn(line);
                if (ble_server_is_connected()) {
                    ble_server_send_notify(line);
                    vTaskDelay(pdMS_TO_TICKS(15));
                }
            }
        }
        if (ble_server_is_connected()) {
            ble_server_send_notify("SRVDONE\n");
        }
        return;
    }

    // Multi-Servo Add: "srv_add <gpio> <side:C|L|R> <min> <max> <inv:0|1> <name>"
    if (strncmp(p, "srv_add ", 8) == 0) {
        int gpio = -1, min_a = 0, max_a = 135, inv = 0;
        char side_s[8] = "C";
        char name_s[SERVO_NAME_MAX_LEN] = "";
        int consumed = 0;
        int parsed = sscanf(p + 8, "%d %7s %d %d %d %n", &gpio, side_s, &min_a, &max_a, &inv, &consumed);
        if (parsed >= 2) {
            if (parsed == 5 && consumed > 0) {
                strncpy(name_s, p + 8 + consumed, SERVO_NAME_MAX_LEN - 1);
                name_s[SERVO_NAME_MAX_LEN - 1] = '\0';
            }
            int id = servo_add(gpio, name_s, parse_side_char(side_s), min_a, max_a, inv != 0);
            if (id >= 0) {
                servo_slot_t slot;
                servo_get_slot(id, &slot);
                char line[96];
                format_servo_line(&slot, line, sizeof(line));
                print_fn(line);
                ble_server_send_notify(line);
                command_notify_status();
            } else {
                print_fn(">> Error: Failed to add servo (invalid or used GPIO, or max 8 reached).\n");
            }
        } else {
            print_fn(">> Usage: srv_add <gpio> <C|L|R> <min> <max> <0|1> <name>\n");
        }
        return;
    }

    // Multi-Servo Remove: "srv_del <id>"
    if (strncmp(p, "srv_del ", 8) == 0) {
        int id = atoi(p + 8);
        if (servo_remove(id)) {
            char msg[48];
            snprintf(msg, sizeof(msg), "SRVDEL:%d\n", id);
            print_fn(msg);
            ble_server_send_notify(msg);
            command_notify_status();
        } else {
            print_fn(">> Error: Invalid servo id.\n");
        }
        return;
    }

    // Multi-Servo Configure: "srv_cfg <id> <gpio> <side:C|L|R> <min> <max> <trim> <inv:0|1> <name>"
    if (strncmp(p, "srv_cfg ", 8) == 0) {
        int id = -1, gpio = -1, min_a = 0, max_a = 135, trim = 0, inv = 0;
        char side_s[8] = "C";
        char name_s[SERVO_NAME_MAX_LEN] = "";
        int consumed = 0;
        int parsed = sscanf(p + 8, "%d %d %7s %d %d %d %d %n",
                            &id, &gpio, side_s, &min_a, &max_a, &trim, &inv, &consumed);
        if (parsed >= 7) {
            if (consumed > 0) {
                strncpy(name_s, p + 8 + consumed, SERVO_NAME_MAX_LEN - 1);
                name_s[SERVO_NAME_MAX_LEN - 1] = '\0';
            }
            if (servo_update_config(id, gpio, name_s, parse_side_char(side_s), min_a, max_a, trim, inv != 0)) {
                servo_slot_t slot;
                servo_get_slot(id, &slot);
                char line[96];
                format_servo_line(&slot, line, sizeof(line));
                print_fn(line);
                ble_server_send_notify(line);
            } else {
                print_fn(">> Error: Failed to update servo config (invalid or conflicting GPIO).\n");
            }
        } else {
            print_fn(">> Usage: srv_cfg <id> <gpio> <C|L|R> <min> <max> <trim> <0|1> <name>\n");
        }
        return;
    }

    // Individual Servo Angle: "srv <id> <angle>"
    if (strncmp(p, "srv ", 4) == 0) {
        int id = -1, ang = 0;
        if (sscanf(p + 4, "%d %d", &id, &ang) == 2 && servo_set_angle_id(id, ang)) {
            servo_slot_t slot;
            servo_get_slot(id, &slot);
            char msg[48];
            snprintf(msg, sizeof(msg), "SRVANG:%d=%d\n", id, slot.angle);
            print_fn(msg);
            ble_server_send_notify(msg);
        } else {
            print_fn(">> Usage: srv <id> <angle>\n");
        }
        return;
    }

    // Side Angle: "srv_side <L|R|C> <angle>"
    if (strncmp(p, "srv_side ", 9) == 0) {
        char side_s[8] = "C";
        int ang = 0;
        if (sscanf(p + 9, "%7s %d", side_s, &ang) == 2) {
            int side = parse_side_char(side_s);
            servo_set_side_angle(side, ang);
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Side %c servos moved to %d deg\n", side_to_char(side), ang);
            print_fn(msg);
            command_notify_servos();
        } else {
            print_fn(">> Usage: srv_side <L|R|C> <angle>\n");
        }
        return;
    }

    // Individual Servo Trim: "srv_trim <id> <trim>"
    if (strncmp(p, "srv_trim ", 9) == 0) {
        int id = -1, tr = 0;
        if (sscanf(p + 9, "%d %d", &id, &tr) == 2 && servo_set_trim(id, tr)) {
            servo_slot_t slot;
            servo_get_slot(id, &slot);
            char msg[48];
            snprintf(msg, sizeof(msg), "SRVTRIM:%d=%d\n", id, slot.trim);
            print_fn(msg);
            ble_server_send_notify(msg);
        } else {
            print_fn(">> Usage: srv_trim <id> <-45..45>\n");
        }
        return;
    }

    // Side Trim commands
    if (strncmp(p, "side_trim_nudge ", 16) == 0) {
        char side_s[8] = "L";
        int delta = 0;
        if (sscanf(p + 16, "%7s %d", side_s, &delta) == 2) {
            int side = parse_side_char(side_s);
            servo_nudge_side_trim(side, delta);
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Side %c trim nudged by %+d\n", side_to_char(side), delta);
            print_fn(msg);
            command_notify_servos();
        }
        return;
    }
    if (strncmp(p, "side_trim ", 10) == 0) {
        char side_s[8] = "L";
        int tr = 0;
        if (sscanf(p + 10, "%7s %d", side_s, &tr) == 2) {
            int side = parse_side_char(side_s);
            servo_set_side_trim(side, tr);
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Side %c trim set to %+d\n", side_to_char(side), tr);
            print_fn(msg);
            command_notify_servos();
        }
        return;
    }

    if (strcmp(p, "srv_cal_save") == 0) {
        servo_save_nvs();
        print_fn(">> Servo trims and configurations saved to NVS Flash.\n");
        ble_server_send_notify("SRVSAVED:1\n");
        return;
    }

    if (strcmp(p, "srv_reset") == 0) {
        servo_reset_defaults();
        print_fn(">> Servos reset to default.\n");
        command_notify_servos();
        return;
    }

    // Query Hardware GPIOs
    if (strcmp(p, "gethw") == 0) {
        int vrx = 1, vry = 2, sw = 3, k1 = 5, k2 = 6, k3 = 7, k4 = 8;
        joystick_get_pins(&vrx, &vry, &sw, &k1, &k2, &k3, &k4);

        char msg[128];
        snprintf(msg, sizeof(msg),
                 "HWPINS:joy=%d,%d,%d,%d,%d,%d,%d\n",
                 vrx, vry, sw, k1, k2, k3, k4);
        print_fn(msg);
        ble_server_send_notify(msg);
        return;
    }

    // Reprogram Hardware GPIOs: "setpins joy <vrx> <vry> <sw> <k1> <k2> <k3> <k4>"
    if (strncmp(p, "setpins ", 8) == 0) {
        const char *arg = p + 8;
        if (strncmp(arg, "joy ", 4) == 0) {
            int vrx, vry, sw, k1, k2, k3, k4;
            if (sscanf(arg + 4, "%d %d %d %d %d %d %d", &vrx, &vry, &sw, &k1, &k2, &k3, &k4) == 7 &&
                joystick_set_pins(vrx, vry, sw, k1, k2, k3, k4)) {
                print_fn(">> Joystick and button pins updated.\n");
                command_notify_hw_pins();
            } else {
                print_fn(">> Error: Invalid joystick pins (VRX/VRY require ADC1 GPIO 1-10 or -1).\n");
            }
        } else {
            print_fn(">> Usage: setpins joy <vrx> <vry> <sw> <k1> <k2> <k3> <k4>\n");
        }
        return;
    }

    if (strncmp(p, "angle ", 6) == 0) {
        int req_angle = atoi(p + 6);
        if (req_angle >= 0 && req_angle <= 180) {
            servo_set_angle(req_angle);
            char msg[64];
            snprintf(msg, sizeof(msg), ">> Servo(s) moved to %d deg\n", servo_get_angle());
            print_fn(msg);
            command_notify_status();
        } else {
            print_fn(">> Error: Angle must be between 0 and 180 degrees.\n");
        }
        return;
    }

    if (strcmp(p, "status") == 0) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 ">> Servo: %d deg (%d active) | Auto-Retract: %s | BLE: %s (%s)\n",
                 servo_get_angle(), servo_get_active_count(),
                 s_auto_retract_enabled ? "ON" : "OFF",
                 ble_server_is_connected() ? "Connected" : "Advertising",
                 ble_server_get_name());
        print_fn(msg);
        command_notify_status();
        return;
    }

    if (strcmp(p, "help") == 0 || strcmp(p, "?") == 0) {
        print_fn("Available Commands:\n"
                 "  0 - 180                     : Move active servo(s)\n"
                 "  nudge <+/-deg>              : Nudge active servo(s)\n"
                 "  getname / setname <name>    : Query or rename BLE advertising name\n"
                 "  getservos / srv_reset       : Query or reset dynamic servos\n"
                 "  srv_add <gpio> <C|L|R> <min> <max> <inv> <name>\n"
                 "  srv_del <id>                : Remove servo slot\n"
                 "  srv_cfg <id> <gpio> <C|L|R> <min> <max> <trim> <inv> <name>\n"
                 "  srv <id> <deg>              : Move specific servo\n"
                 "  srv_side <L|R|C> <deg>      : Move Left/Right/Center servos\n"
                 "  srv_trim <id> <trim>        : Trim single servo (-45..45)\n"
                 "  side_trim <L|R> <trim>      : Trim Left or Right side\n"
                 "  srv_cal_save                : Save trims & configs to NVS\n"
                 "  gethw / setpins joy <...>   : Query or remap joystick GPIOs\n"
                 "  autoretract <on/off/toggle> : Hold-to-open retract mode\n"
                 "  status / reboot             : System status / restart\n");
        return;
    }

    if (strcmp(p, "reboot") == 0 || strcmp(p, "restart") == 0) {
        print_fn("Rebooting ESP32-S3...\n");
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
        return;
    }

    char err_msg[64];
    snprintf(err_msg, sizeof(err_msg), ">> Unknown command: '%s'. Enter 'help'.\n", p);
    print_fn(err_msg);
}

void command_on_ble_received(const char *cmd, void (*reply_fn)(const char *reply)) {
    ESP_LOGI(TAG, "BLE Command: '%s'", cmd);
    command_process(cmd, reply_fn);
}
