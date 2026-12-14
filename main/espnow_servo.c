#include "espnow_servo.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"

#include "servo.h"
#include "motor.h"
#include "gpio_map.h"

static const char *TAG = "ESPNOW";

#define PKT_DISCOVER          1
#define PKT_CMD               2
#define PKT_STATUS            3
#define PKT_MOTOR             4          // angle = speed 0..100, flags: MOTOR_FWD / MOTOR_REV, neither = stop
#define MOTOR_FWD             0x01
#define MOTOR_REV             0x02
#define CMD_ANGLE_VALID       0x01
#define STATUS_GPIO_REJECTED  0x01

#define WATCH_SLOT_NAME       "Watch"
#define HEARTBEAT_MS          500
#define MIN_REPLY_GAP_MS      250
#define MOTOR_FAILSAFE_MS     600        // the watch sends MOTOR every 100 ms: silence this long = stop the motor
#define MOTOR_DEAD_TIME_MS    120        // pause at zero when the direction flips (protects the H-bridge)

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
static int s_ctrl_id = -1;
static bool s_gpio_rejected = false;
static int s_rejected_gpio = -1;
static uint8_t s_status_seq = 0;
static TickType_t s_last_status = 0;
static bool s_motor_driven = false;      // the watch is driving a motor right now (so the failsafe may stop it)
static TickType_t s_last_motor = 0;
static int s_motor_dir = 0;              // -1 reverse, 0 stopped, +1 forward (last command from the watch)

static const uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static int get_active_ctrl_id(void)
{
    if (s_ctrl_id >= 0 && servo_get_gpio(s_ctrl_id) >= 0) {
        return s_ctrl_id;
    }
    // No servo chosen by the watch yet: drive the first configured servo slot (GPIO 4 "MainClaw" by default)
    for (int i = 0; i < SERVO_MAX; i++) {
        if (servo_get_gpio(i) >= 0) {
            s_ctrl_id = i;
            return i;
        }
    }
    return -1;
}

static bool ensure_peer(const uint8_t *mac)
{
    if (esp_now_is_peer_exist(mac)) return true;
    esp_now_peer_info_t pi;
    memset(&pi, 0, sizeof(pi));
    memcpy(pi.peer_addr, mac, 6);
    pi.channel = 1;
    pi.ifidx = WIFI_IF_AP;
    pi.encrypt = false;
    return esp_now_add_peer(&pi) == ESP_OK;
}

static void adopt_peer(const uint8_t *mac)
{
    if (s_have_peer && memcmp(s_peer, mac, 6) == 0) return;
    if (!ensure_peer(mac)) return;
    if (s_have_peer && memcmp(s_peer, BROADCAST_MAC, 6) != 0) {
        esp_now_del_peer(s_peer);
    }
    memcpy(s_peer, mac, 6);
    s_have_peer = true;
    ESP_LOGI(TAG, "Watch connected: %02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void send_status(void)
{
    if (!s_have_peer) return;

    int id = get_active_ctrl_id();
    int cur_gpio = (id >= 0) ? servo_get_gpio(id) : 0;
    if (cur_gpio < 0) cur_gpio = 0;

    servo_packet_t p;
    memset(&p, 0, sizeof(p));
    p.magic[0] = 'W';
    p.magic[1] = 'S';
    p.type = PKT_STATUS;
    p.seq = s_status_seq++;
    p.angle = (uint8_t)servo_master();
    p.gpio = (uint8_t)cur_gpio;
    p.flags = s_gpio_rejected ? STATUS_GPIO_REJECTED : 0;
    uint8_t pri = 1;
    wifi_second_chan_t sec;
    if (esp_wifi_get_channel(&pri, &sec) != ESP_OK || pri < 1 || pri > 13) pri = 1;
    p.channel = pri;

    esp_now_send(s_peer, (const uint8_t *)&p, sizeof(p));
    s_last_status = xTaskGetTickCount();
}

static bool apply_gpio(int gpio)
{
    if (!gpiomap_is_safe(gpio)) {
        ESP_LOGW(TAG, "Watch requested pin GPIO %d is not allowed", gpio);
        return false;
    }

    int existing = servo_find_by_gpio(gpio);
    if (existing >= 0) {
        s_ctrl_id = existing;
        return true;
    }

    char err[64];
    if (s_ctrl_id >= 0) {
        if (servo_cfg(s_ctrl_id, gpio, 'C', 0, 180, 0, false, WATCH_SLOT_NAME, err, sizeof(err))) {
            return true;
        }
        return false;
    }

    int id = -1;
    if (servo_add(gpio, 'C', 0, 180, false, WATCH_SLOT_NAME, &id, err, sizeof(err))) {
        s_ctrl_id = id;
        return true;
    }
    return false;
}

static void motor_halt(void)
{
    if (s_motor_driven) {
        int mid = motor_first_active();
        if (mid >= 0) motor_set_speed(mid, 0);
    }
    s_motor_driven = false;
    s_motor_dir = 0;
}

static void handle_motor(const rx_item_t *it)
{
    const servo_packet_t *p = &it->pkt;
    adopt_peer(it->mac);

    int dir = (p->flags & MOTOR_FWD) ? 1 : ((p->flags & MOTOR_REV) ? -1 : 0);
    int spd = p->angle > 100 ? 100 : p->angle;
    if (spd == 0) dir = 0;

    int mid = motor_first_active();
    if (mid < 0) {
        s_motor_driven = false;
        s_motor_dir = 0;
        return;                                   // no DC motor configured on this board
    }
    s_last_motor = xTaskGetTickCount();
    if (dir == 0) {
        if (s_motor_driven) motor_set_speed(mid, 0);
        s_motor_driven = false;
        s_motor_dir = 0;
        return;
    }
    if (s_motor_dir != 0 && s_motor_dir != dir) {
        motor_set_speed(mid, 0);                  // reversing: stop first, then wait before the other direction
        vTaskDelay(pdMS_TO_TICKS(MOTOR_DEAD_TIME_MS));
    }
    s_motor_driven = true;
    s_motor_dir = dir;
    motor_set_speed(mid, dir * spd);
}

static void handle_cmd(const rx_item_t *it)
{
    const servo_packet_t *p = &it->pkt;
    adopt_peer(it->mac);

    bool changed = false;
    if (p->gpio > 0) {
        int cur_gpio = (s_ctrl_id >= 0) ? servo_get_gpio(s_ctrl_id) : -1;
        if (cur_gpio != (int)p->gpio) {
            if ((int)p->gpio != s_rejected_gpio) {
                bool ok = apply_gpio(p->gpio);
                s_rejected_gpio = ok ? -1 : (int)p->gpio;
                s_gpio_rejected = !ok;
                changed = true;
            }
        } else {
            s_gpio_rejected = false;
            s_rejected_gpio = -1;
        }
    }

    if (p->flags & CMD_ANGLE_VALID) {
        int a = p->angle > 180 ? 180 : p->angle;
        int id = get_active_ctrl_id();
        if (id >= 0) {
            servo_set(id, a);
        } else {
            servo_set_master(a);
        }
    }

    if (changed || (xTaskGetTickCount() - s_last_status) >= pdMS_TO_TICKS(MIN_REPLY_GAP_MS)) {
        send_status();
    }
}

static void rx_task(void *arg)
{
    (void)arg;
    rx_item_t it;
    for (;;) {
        if (xQueueReceive(s_queue, &it, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (it.pkt.type == PKT_DISCOVER) {
                adopt_peer(it.mac);
                send_status();
            } else if (it.pkt.type == PKT_CMD) {
                handle_cmd(&it);
            } else if (it.pkt.type == PKT_MOTOR) {
                handle_motor(&it);
            }
        }
        // Failsafe: the watch went quiet (out of range, app closed, battery) -> never leave the motor running
        if (s_motor_driven && (xTaskGetTickCount() - s_last_motor) >= pdMS_TO_TICKS(MOTOR_FAILSAFE_MS)) {
            ESP_LOGW(TAG, "no MOTOR packet for %d ms: motor stopped", MOTOR_FAILSAFE_MS);
            motor_halt();
        }
        if (s_have_peer && (xTaskGetTickCount() - s_last_status) >= pdMS_TO_TICKS(HEARTBEAT_MS)) {
            send_status();
        }
    }
}

static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (!info || !data || len != (int)sizeof(servo_packet_t) || data[0] != 'W' || data[1] != 'S') {
        return;
    }
    rx_item_t it;
    memcpy(it.mac, info->src_addr, 6);
    memcpy(&it.pkt, data, sizeof(servo_packet_t));
    xQueueSend(s_queue, &it, 0);
}

void espnow_servo_init(void)
{
    s_queue = xQueueCreate(8, sizeof(rx_item_t));

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t ev = esp_event_loop_create_default();      // another module may have created it already
    if (ev != ESP_OK && ev != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(ev);

    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strcpy((char *)ap_cfg.ap.ssid, "ESP32S3-Servo");
    ap_cfg.ap.ssid_len = (uint8_t)strlen("ESP32S3-Servo");
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 2;
    ap_cfg.ap.beacon_interval = 100;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Always-awake radio on a plain 20 MHz channel: ESP-NOW frames must be heard while BLE is also running
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);

    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_recv_cb(on_recv));

    ensure_peer(BROADCAST_MAC);

    xTaskCreate(rx_task, "espnow_rx", 3584, NULL, 5, NULL);
    uint8_t ap_mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_AP, ap_mac);
    ESP_LOGI(TAG, "ESP-NOW receiver active on channel 1, SoftAP MAC %02x:%02x:%02x:%02x:%02x:%02x (the watch's servo_mac may be this or the base MAC)",
             ap_mac[0], ap_mac[1], ap_mac[2], ap_mac[3], ap_mac[4], ap_mac[5]);
}