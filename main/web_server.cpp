#include "web_server.h"
#include "servo_controller.h"
#include "ble_server.h"
#include "joystick.h"
#include "command_processor.h"
#include "console_serial.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdio.h>

static const char *TAG = "WEB_SERVER";
static httpd_handle_t server = NULL;

extern const uint8_t web_ui_html_start[] asm("_binary_web_ui_html_start");
extern const uint8_t web_ui_html_end[]   asm("_binary_web_ui_html_end");

static void set_cors_headers(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static void url_decode(char *dst, const char *src, size_t dst_len) {
    size_t d = 0;
    while (*src && d + 1 < dst_len) {
        if (*src == '%' && isxdigit((unsigned char)*(src + 1)) && isxdigit((unsigned char)*(src + 2))) {
            char hex[3] = { src[1], src[2], '\0' };
            dst[d++] = (char)strtol(hex, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            dst[d++] = ' ';
            src++;
        } else {
            dst[d++] = *src++;
        }
    }
    dst[d] = '\0';
}

static void json_escape(char *dst, const char *src, size_t dst_len) {
    size_t d = 0;
    while (*src && d + 2 < dst_len) {
        if (*src == '"' || *src == '\\') {
            dst[d++] = '\\';
        }
        if ((unsigned char)*src >= 0x20) {
            dst[d++] = *src;
        }
        src++;
    }
    dst[d] = '\0';
}

static int parse_side_param(const char *s) {
    if (!s || !s[0]) return SERVO_SIDE_CENTER;
    char c = (char)toupper((unsigned char)s[0]);
    if (c == 'L' || c == '1') return SERVO_SIDE_LEFT;
    if (c == 'R' || c == '2') return SERVO_SIDE_RIGHT;
    return SERVO_SIDE_CENTER;
}

static const char *side_to_str(int side) {
    if (side == SERVO_SIDE_LEFT) return "L";
    if (side == SERVO_SIDE_RIGHT) return "R";
    return "C";
}

static esp_err_t send_servos_json(httpd_req_t *req) {
    char *json = (char *)malloc(2048);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    int off = snprintf(json, 2048, "{\"max_slots\":%d,\"active_count\":%d,\"servos\":[",
                       SERVO_MAX_SLOTS, servo_get_active_count());
    bool first = true;
    servo_slot_t slot;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (servo_get_slot(i, &slot) && slot.active) {
            char esc_name[SERVO_NAME_MAX_LEN * 2];
            json_escape(esc_name, slot.name, sizeof(esc_name));
            off += snprintf(json + off, 2048 - off,
                            "%s{\"id\":%d,\"gpio\":%d,\"side\":\"%s\",\"angle\":%d,\"trim\":%d,"
                            "\"min\":%d,\"max\":%d,\"inv\":%s,\"name\":\"%s\"}",
                            first ? "" : ",",
                            slot.id, slot.gpio, side_to_str(slot.side),
                            slot.angle, slot.trim, slot.min_angle, slot.max_angle,
                            slot.inverted ? "true" : "false", esc_name);
            first = false;
        }
    }
    snprintf(json + off, 2048 - off, "]}");

    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return ESP_OK;
}

static esp_err_t root_get_handler(httpd_req_t *req) {
    size_t html_len = (size_t)(web_ui_html_end - web_ui_html_start);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)web_ui_html_start, html_len);
    return ESP_OK;
}

static esp_err_t captive_redirect_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err) {
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t set_angle_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char param[16] = {0};
        if (httpd_query_key_value(query, "angle", param, sizeof(param)) == ESP_OK) {
            servo_set_angle(atoi(param));
            command_notify_status();
            char resp[32];
            snprintf(resp, sizeof(resp), "OK %d", servo_get_angle());
            set_cors_headers(req);
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'angle' param");
    return ESP_FAIL;
}

static esp_err_t get_status_handler(httpd_req_t *req) {
    char esc_name[BLE_DEVICE_NAME_MAX_LEN * 2 + 4];
    json_escape(esc_name, ble_server_get_name(), sizeof(esc_name));

    char json_resp[224];
    snprintf(json_resp, sizeof(json_resp),
             "{\"angle\":%d,\"max_angle\":%d,\"servo_count\":%d,\"autoretract\":%d,\"ble_name\":\"%s\"}",
             servo_get_angle(), servo_get_global_max_angle(), servo_get_active_count(),
             command_get_auto_retract() ? 1 : 0, esc_name);
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json_resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_ble_name_handler(httpd_req_t *req) {
    char query[160] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char raw_name[96] = {0};
        if (httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) == ESP_OK) {
            char decoded_name[BLE_DEVICE_NAME_MAX_LEN + 16] = {0};
            url_decode(decoded_name, raw_name, sizeof(decoded_name));
            if (!ble_server_set_name(decoded_name)) {
                set_cors_headers(req);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid BLE name (1-24 ASCII chars)");
                return ESP_FAIL;
            }
            command_notify_ble_name();
        }
    }

    char esc_name[BLE_DEVICE_NAME_MAX_LEN * 2 + 4];
    json_escape(esc_name, ble_server_get_name(), sizeof(esc_name));
    char json_resp[128];
    snprintf(json_resp, sizeof(json_resp),
             "{\"name\":\"%s\",\"connected\":%s}",
             esc_name, ble_server_is_connected() ? "true" : "false");
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json_resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_servos_handler(httpd_req_t *req) {
    return send_servos_json(req);
}

static esp_err_t api_servo_add_handler(httpd_req_t *req) {
    char query[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_gpio[12] = {0}, p_side[8] = "C", p_min[12] = "0", p_max[12] = "135", p_inv[8] = "0";
        char p_name_raw[SERVO_NAME_MAX_LEN * 3] = {0};
        char p_name[SERVO_NAME_MAX_LEN] = {0};

        httpd_query_key_value(query, "gpio", p_gpio, sizeof(p_gpio));
        httpd_query_key_value(query, "side", p_side, sizeof(p_side));
        httpd_query_key_value(query, "min",  p_min,  sizeof(p_min));
        httpd_query_key_value(query, "max",  p_max,  sizeof(p_max));
        httpd_query_key_value(query, "inv",  p_inv,  sizeof(p_inv));
        httpd_query_key_value(query, "name", p_name_raw, sizeof(p_name_raw));
        url_decode(p_name, p_name_raw, sizeof(p_name));

        if (p_gpio[0]) {
            int id = servo_add(atoi(p_gpio), p_name, parse_side_param(p_side),
                               atoi(p_min), atoi(p_max), atoi(p_inv) != 0);
            if (id >= 0) {
                command_notify_servos();
                return send_servos_json(req);
            }
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid/used GPIO or max slots reached");
            return ESP_FAIL;
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'gpio' param");
    return ESP_FAIL;
}

static esp_err_t api_servo_remove_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_id[12] = {0};
        if (httpd_query_key_value(query, "id", p_id, sizeof(p_id)) == ESP_OK) {
            if (servo_remove(atoi(p_id))) {
                command_notify_servos();
                return send_servos_json(req);
            }
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid servo id");
    return ESP_FAIL;
}

static esp_err_t api_servo_update_handler(httpd_req_t *req) {
    char query[224] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_id[12] = {0};
        if (httpd_query_key_value(query, "id", p_id, sizeof(p_id)) == ESP_OK) {
            int id = atoi(p_id);
            servo_slot_t cur;
            if (!servo_get_slot(id, &cur) || !cur.active) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Servo slot not active");
                return ESP_FAIL;
            }
            char buf[SERVO_NAME_MAX_LEN * 3] = {0};
            int gpio = cur.gpio, side = cur.side, min_a = cur.min_angle, max_a = cur.max_angle, trim = cur.trim;
            bool inv = cur.inverted;
            char name[SERVO_NAME_MAX_LEN];
            strncpy(name, cur.name, sizeof(name));

            if (httpd_query_key_value(query, "gpio", buf, sizeof(buf)) == ESP_OK) gpio = atoi(buf);
            if (httpd_query_key_value(query, "side", buf, sizeof(buf)) == ESP_OK) side = parse_side_param(buf);
            if (httpd_query_key_value(query, "min",  buf, sizeof(buf)) == ESP_OK) min_a = atoi(buf);
            if (httpd_query_key_value(query, "max",  buf, sizeof(buf)) == ESP_OK) max_a = atoi(buf);
            if (httpd_query_key_value(query, "trim", buf, sizeof(buf)) == ESP_OK) trim = atoi(buf);
            if (httpd_query_key_value(query, "inv",  buf, sizeof(buf)) == ESP_OK) inv = (atoi(buf) != 0 || strcmp(buf, "true") == 0);
            if (httpd_query_key_value(query, "name", buf, sizeof(buf)) == ESP_OK) url_decode(name, buf, sizeof(name));

            if (servo_update_config(id, gpio, name, side, min_a, max_a, trim, inv)) {
                command_notify_servos();
                return send_servos_json(req);
            }
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid or conflicting GPIO");
            return ESP_FAIL;
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'id' param");
    return ESP_FAIL;
}

static esp_err_t api_servo_set_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_id[12] = {0}, p_ang[12] = {0};
        if (httpd_query_key_value(query, "id", p_id, sizeof(p_id)) == ESP_OK &&
            httpd_query_key_value(query, "angle", p_ang, sizeof(p_ang)) == ESP_OK) {
            int ang = atoi(p_ang);
            if (strcmp(p_id, "all") == 0) {
                servo_set_angle(ang);
            } else {
                servo_set_angle_id(atoi(p_id), ang);
            }
            command_notify_status();
            set_cors_headers(req);
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing params");
    return ESP_FAIL;
}

static esp_err_t api_servo_trim_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_id[12] = {0}, p_trim[12] = {0};
        if (httpd_query_key_value(query, "id", p_id, sizeof(p_id)) == ESP_OK &&
            httpd_query_key_value(query, "trim", p_trim, sizeof(p_trim)) == ESP_OK) {
            if (servo_set_trim(atoi(p_id), atoi(p_trim))) {
                return send_servos_json(req);
            }
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid trim params");
    return ESP_FAIL;
}

static esp_err_t api_servo_side_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_side[8] = {0}, p_ang[12] = {0};
        if (httpd_query_key_value(query, "side", p_side, sizeof(p_side)) == ESP_OK &&
            httpd_query_key_value(query, "angle", p_ang, sizeof(p_ang)) == ESP_OK) {
            servo_set_side_angle(parse_side_param(p_side), atoi(p_ang));
            return send_servos_json(req);
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing side/angle");
    return ESP_FAIL;
}

static esp_err_t api_servo_side_trim_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char p_side[8] = {0}, p_val[12] = {0};
        if (httpd_query_key_value(query, "side", p_side, sizeof(p_side)) == ESP_OK) {
            int side = parse_side_param(p_side);
            if (httpd_query_key_value(query, "delta", p_val, sizeof(p_val)) == ESP_OK) {
                servo_nudge_side_trim(side, atoi(p_val));
                return send_servos_json(req);
            }
            if (httpd_query_key_value(query, "trim", p_val, sizeof(p_val)) == ESP_OK) {
                servo_set_side_trim(side, atoi(p_val));
                return send_servos_json(req);
            }
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing side/trim");
    return ESP_FAIL;
}

static esp_err_t api_servo_save_handler(httpd_req_t *req) {
    servo_save_nvs();
    set_cors_headers(req);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "SAVED", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_servo_reset_handler(httpd_req_t *req) {
    servo_reset_defaults();
    return send_servos_json(req);
}

static esp_err_t send_hw_json(httpd_req_t *req) {
    int vrx = 1, vry = 2, sw = 3, k1 = 5, k2 = 6, k3 = 7, k4 = 8;
    joystick_get_pins(&vrx, &vry, &sw, &k1, &k2, &k3, &k4);

    char json[256];
    snprintf(json, sizeof(json),
             "{\"joystick\":{\"vrx\":%d,\"vry\":%d,\"sw\":%d,\"k1\":%d,\"k2\":%d,\"k3\":%d,\"k4\":%d}}",
             vrx, vry, sw, k1, k2, k3, k4);

    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_hw_get_handler(httpd_req_t *req) {
    return send_hw_json(req);
}

static esp_err_t api_hw_pins_handler(httpd_req_t *req) {
    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char type[16] = {0};
        if (httpd_query_key_value(query, "type", type, sizeof(type)) == ESP_OK) {
            if (strcmp(type, "joystick") == 0) {
                char p[7][12] = {{0}};
                if (httpd_query_key_value(query, "vrx", p[0], 12) == ESP_OK &&
                    httpd_query_key_value(query, "vry", p[1], 12) == ESP_OK &&
                    httpd_query_key_value(query, "sw",  p[2], 12) == ESP_OK &&
                    httpd_query_key_value(query, "k1",  p[3], 12) == ESP_OK &&
                    httpd_query_key_value(query, "k2",  p[4], 12) == ESP_OK &&
                    httpd_query_key_value(query, "k3",  p[5], 12) == ESP_OK &&
                    httpd_query_key_value(query, "k4",  p[6], 12) == ESP_OK) {
                    if (joystick_set_pins(atoi(p[0]), atoi(p[1]), atoi(p[2]),
                                          atoi(p[3]), atoi(p[4]), atoi(p[5]), atoi(p[6]))) {
                        command_notify_hw_pins();
                        return send_hw_json(req);
                    }
                }
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid joystick GPIOs");
                return ESP_FAIL;
            }
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid hardware parameters");
    return ESP_FAIL;
}

static char s_http_cmd_resp[512];
static size_t s_http_cmd_len = 0;
static void http_cmd_capture(const char *str) {
    if (!str) return;
    size_t l = strlen(str);
    if (s_http_cmd_len + l < sizeof(s_http_cmd_resp)) {
        memcpy(s_http_cmd_resp + s_http_cmd_len, str, l);
        s_http_cmd_len += l;
        s_http_cmd_resp[s_http_cmd_len] = '\0';
    }
}

static esp_err_t api_cmd_handler(httpd_req_t *req) {
    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char raw[192] = {0}, decoded[192] = {0};
        if (httpd_query_key_value(query, "c", raw, sizeof(raw)) == ESP_OK) {
            url_decode(decoded, raw, sizeof(decoded));
            s_http_cmd_len = 0;
            s_http_cmd_resp[0] = '\0';
            command_process(decoded, http_cmd_capture);
            set_cors_headers(req);
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_send(req, s_http_cmd_len ? s_http_cmd_resp : "OK", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'c' param");
    return ESP_FAIL;
}

static esp_err_t autoretract_handler(httpd_req_t *req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16] = {0};
        if (httpd_query_key_value(query, "val", val, sizeof(val)) == ESP_OK ||
            httpd_query_key_value(query, "enable", val, sizeof(val)) == ESP_OK) {
            bool en = (atoi(val) != 0 || strcmp(val, "on") == 0 || strcmp(val, "true") == 0);
            command_set_auto_retract(en);
            char resp[32];
            snprintf(resp, sizeof(resp), "OK %d", en ? 1 : 0);
            set_cors_headers(req);
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }
    }
    char resp[32];
    snprintf(resp, sizeof(resp), "{\"autoretract\":%d}", command_get_auto_retract() ? 1 : 0);
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void reg_get(const char *path, esp_err_t (*handler)(httpd_req_t *)) {
    httpd_uri_t uri = {};
    uri.uri = path;
    uri.method = HTTP_GET;
    uri.handler = handler;
    uri.user_ctx = NULL;
    httpd_register_uri_handler(server, &uri);
}

void web_server_init(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 30;
    config.stack_size = 6144;
    config.lru_purge_enable = true;

    if (httpd_start(&server, &config) == ESP_OK) {
        reg_get("/", root_get_handler);
        reg_get("/set", set_angle_handler);
        reg_get("/get", get_status_handler);
        reg_get("/autoretract", autoretract_handler);

        // BLE, Multi-Servo & Joystick REST API
        reg_get("/api/ble/name", api_ble_name_handler);
        reg_get("/api/servos", api_servos_handler);
        reg_get("/api/servo/add", api_servo_add_handler);
        reg_get("/api/servo/remove", api_servo_remove_handler);
        reg_get("/api/servo/update", api_servo_update_handler);
        reg_get("/api/servo/set", api_servo_set_handler);
        reg_get("/api/servo/trim", api_servo_trim_handler);
        reg_get("/api/servo/side", api_servo_side_handler);
        reg_get("/api/servo/side_trim", api_servo_side_trim_handler);
        reg_get("/api/servo/save", api_servo_save_handler);
        reg_get("/api/servo/reset", api_servo_reset_handler);
        reg_get("/api/hw/get", api_hw_get_handler);
        reg_get("/api/hw/pins", api_hw_pins_handler);
        reg_get("/api/cmd", api_cmd_handler);

        // Captive Portal redirects
        reg_get("/hotspot-detect.html", captive_redirect_handler);
        reg_get("/canonical.html", captive_redirect_handler);
        reg_get("/library/test/success.html", captive_redirect_handler);
        reg_get("/generate_204", captive_redirect_handler);
        reg_get("/gen_204", captive_redirect_handler);
        reg_get("/ncsi.txt", captive_redirect_handler);
        reg_get("/connecttest.txt", captive_redirect_handler);

        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);

        ESP_LOGI(TAG, "HTTP Server active on port 80 (BLE, Multi-Servo & Joystick API ready)");
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server!");
    }
}
