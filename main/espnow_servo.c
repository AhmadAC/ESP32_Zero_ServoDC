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
#include "gpio_map.h"

static const char *TAG = "ESPNOW";

#define PKT_DISCOVER          1
#define PKT_CMD               2
#define PKT_STATUS            3
#define CMD_ANGLE_VALID       0x01
#define STATUS_GPIO_REJECTED  0x01

#define WATCH_SLOT_NAME       "Watch"
#define HEARTBEAT_MS          500
#define MIN_REPLY_GAP_MS      250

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

static const uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static int get_active_ctrl_id(void)
{
    if (s_ctrl_id >= 0 && servo_get_gpio(s_ctrl_id) >= 0) {
        return s_ctrl_id;
    }
    int s0 = servo_find_by_gpio(4);
    if (s0 >= 0) {
        s_ctrl_id = s0;
        return s0;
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
    p.channel = 1;

    esp_now_send(s_peer, (const uint8_t *)&p, sizeof(p));
    s_last_status = xTaskGetTickCount();
}

static bool apply_gpio(int gpio)
{
    if (!gpiomap_is_safe(gpio)) {
        ESP_LOGW(TAG, "Watch requested pin GPIO %d is not allowed", gpio);
        return false;
    }

    // 1. If a servo slot is already active on this GPIO (e.g. slot 0 on GPIO 4), control it directly
    int existing = servo_find_by_gpio(gpio);
    if (existing >= 0) {
        s_ctrl_id = existing;
        return true;
    }

    char err[64];
    // 2. If we already control a slot, move it to the newly requested GPIO
    if (s_ctrl_id >= 0) {
        if (servo_cfg(s_ctrl_id, gpio, 'C', 0, 180, 0, false, WATCH_SLOT_NAME, err, sizeof(err))) {
            return true;
        }
        return false;
    }

    // 3. Otherwise, allocate a new slot for the watch
    int id = -1;
    if (servo_add(gpio, 'C', 0, 180, false, WATCH_SLOT_NAME, &id, err, sizeof(err))) {
        s_ctrl_id = id;
        return true;
    }
    return false;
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
        if (xQueueReceive(s_queue, &it, pdMS_TO_TICKS(HEARTBEAT_MS)) == pdTRUE) {
            if (it.pkt.type == PKT_DISCOVER) {
                adopt_peer(it.mac);
                send_status();
            } else if (it.pkt.type == PKT_CMD) {
                handle_cmd(&it);
            }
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
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strcpy((char *)ap_cfg.ap.ssid, "ESP32S3-Servo");
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 2;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_recv_cb(on_recv));

    ensure_peer(BROADCAST_MAC);

    xTaskCreate(rx_task, "espnow_rx", 3584, NULL, 5, NULL);
    ESP_LOGI(TAG, "ESP-NOW receiver active for Watch on channel 1");
}