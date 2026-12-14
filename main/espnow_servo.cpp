// main/espnow_servo.cpp
//
// Watch <-> servo link over ESP-NOW (no router, no pairing step).
//
//   watch  --DISCOVER (broadcast)-->  this board        "anyone there?"        (watch hops channels 1..13)
//   watch  <--STATUS (unicast)------  this board        angle, GPIO, channel
//   watch  --CMD (unicast, ~10 Hz)-->  this board        angle (optional) + the GPIO it wants driven
//   watch  <--STATUS (unicast)------  this board        heartbeat every 500 ms + reply to GPIO changes
//
// The SoftAP is fixed on channel 1 (wifi_manager.cpp), so a watch that starts on channel 1 finds this board
// on its first dwell. Packet layout must match servo_packet_t in the watch (robot_link.h).
//
// GPIO handling: the watch controls the servo slot named "Watch". When the watch asks for another pin the slot
// is re-pinned (or created on the first request). If another slot already uses that pin, the watch simply
// controls that slot. Invalid pins (USB / flash pins) and the joystick / button pins are refused and reported
// back in the STATUS flags.
#include "espnow_servo.h"
#include "servo_controller.h"
#include "joystick.h"
#include "command_processor.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <string.h>

static const char *TAG = "ESPNOW_SERVO";

#define PKT_DISCOVER          1
#define PKT_CMD               2
#define PKT_STATUS            3
#define CMD_ANGLE_VALID       0x01
#define STATUS_GPIO_REJECTED  0x01

#define WATCH_SLOT_NAME       "Watch"
#define HEARTBEAT_MS          500
#define MIN_REPLY_GAP_MS      250
#define MIN_ANGLE_NOTIFY_MS   300

typedef struct __attribute__((packed)) {
    uint8_t magic[2];   // 'W','S'
    uint8_t type;
    uint8_t seq;
    uint8_t angle;
    uint8_t gpio;
    uint8_t flags;
    uint8_t channel;
} servo_packet_t;

typedef struct {
    uint8_t mac[6];
    servo_packet_t pkt;
} rx_item_t;

static QueueHandle_t s_queue = NULL;
static uint8_t s_peer[6];
static bool s_have_peer = false;
static int s_ctrl_id = -1;               // slot the watch controls (-1 = none yet)
static bool s_gpio_rejected = false;
static int s_rejected_gpio = -1;         // last refused pin: do not retry it 10 times a second
static uint8_t s_status_seq = 0;
static TickType_t s_last_status = 0;
static TickType_t s_last_notify = 0;

static const uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// ------------------------------------------------------------------ helpers
static bool is_joystick_pin(int gpio) {
    int p[7];
    joystick_get_pins(&p[0], &p[1], &p[2], &p[3], &p[4], &p[5], &p[6]);
    for (int i = 0; i < 7; i++) {
        if (p[i] == gpio) return true;
    }
    return false;
}

static int find_slot_by_gpio(int gpio) {
    servo_slot_t s;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (servo_get_slot(i, &s) && s.active && s.gpio == gpio) return i;
    }
    return -1;
}

static int find_watch_slot(void) {
    servo_slot_t s;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (servo_get_slot(i, &s) && s.active && strcmp(s.name, WATCH_SLOT_NAME) == 0) return i;
    }
    return -1;
}

static int first_active_slot(void) {
    servo_slot_t s;
    for (int i = 0; i < SERVO_MAX_SLOTS; i++) {
        if (servo_get_slot(i, &s) && s.active) return i;
    }
    return -1;
}

static bool ensure_peer(const uint8_t *mac) {
    if (esp_now_is_peer_exist(mac)) return true;
    esp_now_peer_info_t pi = {};
    memcpy(pi.peer_addr, mac, 6);
    pi.channel = 0;                    // 0 = current channel (the SoftAP channel)
    pi.ifidx = WIFI_IF_AP;             // this board runs in AP mode
    pi.encrypt = false;
    esp_err_t e = esp_now_add_peer(&pi);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "add_peer: %s", esp_err_to_name(e));
        return false;
    }
    return true;
}

static void adopt_peer(const uint8_t *mac) {
    if (s_have_peer && memcmp(s_peer, mac, 6) == 0) return;
    if (!ensure_peer(mac)) return;
    if (s_have_peer && memcmp(s_peer, BROADCAST_MAC, 6) != 0) esp_now_del_peer(s_peer);   // only one watch at a time
    memcpy(s_peer, mac, 6);
    s_have_peer = true;
    ESP_LOGI(TAG, "watch %02x:%02x:%02x:%02x:%02x:%02x connected", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void send_status(void) {
    if (!s_have_peer) return;
    int id = s_ctrl_id >= 0 ? s_ctrl_id : first_active_slot();
    servo_slot_t s = {};
    bool ok = (id >= 0) && servo_get_slot(id, &s) && s.active;

    uint8_t ch = 0;
    wifi_second_chan_t sec;
    esp_wifi_get_channel(&ch, &sec);

    servo_packet_t p = {};
    p.magic[0] = 'W'; p.magic[1] = 'S';
    p.type = PKT_STATUS;
    p.seq = s_status_seq++;
    p.angle = ok ? (uint8_t)s.angle : 0;
    p.gpio = ok ? (uint8_t)s.gpio : 0;
    p.flags = s_gpio_rejected ? STATUS_GPIO_REJECTED : 0;
    p.channel = ch;
    esp_now_send(s_peer, (const uint8_t *)&p, sizeof(p));
    s_last_status = xTaskGetTickCount();
}

// Point the watch at the slot that drives `gpio`. Returns true when the watch now controls that pin.
static bool apply_gpio(int gpio) {
    if (!servo_is_valid_gpio(gpio) || is_joystick_pin(gpio)) {
        ESP_LOGW(TAG, "GPIO %d refused (invalid or used by the joystick / buttons)", gpio);
        return false;
    }

    int id = find_slot_by_gpio(gpio);              // 1) a slot already drives this pin: control it
    if (id >= 0) {
        s_ctrl_id = id;
        return true;
    }

    int wid = find_watch_slot();                    // 2) move the "Watch" slot to the new pin
    if (wid >= 0) {
        servo_slot_t s;
        servo_get_slot(wid, &s);
        if (!servo_update_config(wid, gpio, s.name, s.side, s.min_angle, s.max_angle, s.trim, s.inverted)) return false;
        s_ctrl_id = wid;
        ESP_LOGI(TAG, "'%s' moved to GPIO %d", WATCH_SLOT_NAME, gpio);
        command_notify_servos();
        return true;
    }

    wid = servo_add(gpio, WATCH_SLOT_NAME, SERVO_SIDE_CENTER, 0, 180, false);   // 3) first request: create it
    if (wid < 0) return false;
    s_ctrl_id = wid;
    ESP_LOGI(TAG, "'%s' created on GPIO %d", WATCH_SLOT_NAME, gpio);
    command_notify_servos();
    return true;
}

static void handle_cmd(const rx_item_t &it) {
    const servo_packet_t &p = it.pkt;
    adopt_peer(it.mac);                            // also re-links after this board rebooted

    bool changed = false;
    int cur = -1;
    if (s_ctrl_id >= 0) {
        servo_slot_t s;
        if (servo_get_slot(s_ctrl_id, &s) && s.active) cur = s.gpio;
        else s_ctrl_id = -1;
    }
    if (cur != (int)p.gpio) {
        if ((int)p.gpio != s_rejected_gpio) {
            bool ok = apply_gpio(p.gpio);
            s_rejected_gpio = ok ? -1 : (int)p.gpio;
            s_gpio_rejected = !ok;
            changed = true;
        }                                          // else: still refused, keep reporting it
    } else {
        s_gpio_rejected = false;
        s_rejected_gpio = -1;
    }

    if ((p.flags & CMD_ANGLE_VALID) && s_ctrl_id >= 0) {
        int a = p.angle > 180 ? 180 : p.angle;
        servo_set_angle_id(s_ctrl_id, a);
        TickType_t now = xTaskGetTickCount();
        if (now - s_last_notify >= pdMS_TO_TICKS(MIN_ANGLE_NOTIFY_MS)) {   // keep the web / BLE UIs in sync
            s_last_notify = now;
            command_notify_status();
        }
    }

    if (changed || (xTaskGetTickCount() - s_last_status) >= pdMS_TO_TICKS(MIN_REPLY_GAP_MS)) send_status();
}

static void rx_task(void *arg) {
    (void)arg;
    rx_item_t it;
    while (true) {
        if (xQueueReceive(s_queue, &it, pdMS_TO_TICKS(HEARTBEAT_MS)) == pdTRUE) {
            if (it.pkt.type == PKT_DISCOVER) {
                adopt_peer(it.mac);                // a new watch takes over
                send_status();                     // the announce the watch is waiting for
            } else if (it.pkt.type == PKT_CMD) {
                handle_cmd(it);
            }
        }
        if (s_have_peer && (xTaskGetTickCount() - s_last_status) >= pdMS_TO_TICKS(HEARTBEAT_MS)) send_status();
    }
}

// Runs in the Wi-Fi task: only copy the packet into the queue.
static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
    if (!info || !data || len != (int)sizeof(servo_packet_t) || data[0] != 'W' || data[1] != 'S') return;
    rx_item_t it;
    memcpy(it.mac, info->src_addr, 6);
    memcpy(&it.pkt, data, sizeof(servo_packet_t));
    xQueueSend(s_queue, &it, 0);
}

void espnow_servo_init(void) {
    s_queue = xQueueCreate(8, sizeof(rx_item_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "queue alloc failed");
        return;
    }
    esp_err_t e = esp_now_init();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init: %s", esp_err_to_name(e));
        return;
    }
    esp_now_register_recv_cb(on_recv);
    xTaskCreate(rx_task, "espnow_servo", 4096, NULL, 5, NULL);

    uint8_t mac[6], ch = 0;
    wifi_second_chan_t sec;
    esp_wifi_get_mac(WIFI_IF_AP, mac);
    esp_wifi_get_channel(&ch, &sec);
    ESP_LOGI(TAG, "ESP-NOW servo receiver ready: MAC %02x:%02x:%02x:%02x:%02x:%02x, channel %d",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ch);
}
