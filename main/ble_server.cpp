#include "ble_server.h"
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "BLE_SERVER";
static const char *DEFAULT_DEVICE_NAME = "ESP32S3-Servo";

static char s_device_name[BLE_DEVICE_NAME_MAX_LEN + 1] = "ESP32S3-Servo";
static bool s_nimble_initialized = false;
static bool s_ble_synced = false;

// Nordic UART Service (NUS) UUIDs (Little-Endian)
static const ble_uuid128_t gatt_svr_svc_uart_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);

static const ble_uuid128_t gatt_svr_chr_rx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);

static const ble_uuid128_t gatt_svr_chr_tx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val_handle = 0;
static ble_cmd_callback_t s_cmd_handler = NULL;

static void ble_advertise(void);

static void load_ble_name_nvs(void) {
    strncpy(s_device_name, DEFAULT_DEVICE_NAME, BLE_DEVICE_NAME_MAX_LEN);
    s_device_name[BLE_DEVICE_NAME_MAX_LEN] = '\0';

    nvs_handle_t handle;
    if (nvs_open("ble_cfg", NVS_READONLY, &handle) == ESP_OK) {
        char tmp[BLE_DEVICE_NAME_MAX_LEN + 1] = {0};
        size_t len = sizeof(tmp);
        if (nvs_get_str(handle, "dev_name", tmp, &len) == ESP_OK && tmp[0] != '\0') {
            strncpy(s_device_name, tmp, BLE_DEVICE_NAME_MAX_LEN);
            s_device_name[BLE_DEVICE_NAME_MAX_LEN] = '\0';
        }
        nvs_close(handle);
    }
}

static void save_ble_name_nvs(void) {
    nvs_handle_t handle;
    if (nvs_open("ble_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_str(handle, "dev_name", s_device_name);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static void ble_reply_fn(const char *reply) {
    if (reply != NULL && strlen(reply) > 0) {
        ble_server_send_notify(reply);
    }
}

static int gatt_svr_chr_access_rx(uint16_t conn_handle, uint16_t attr_handle,
                                   struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t om_len = OS_MBUF_PKTLEN(ctxt->om);
        char buf[256];
        if (om_len >= sizeof(buf)) {
            om_len = sizeof(buf) - 1;
        }

        int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, om_len, NULL);
        if (rc == 0) {
            buf[om_len] = '\0';
            while (om_len > 0 && (buf[om_len - 1] == '\r' || buf[om_len - 1] == '\n')) {
                buf[--om_len] = '\0';
            }
            if (s_cmd_handler != NULL && om_len > 0) {
                s_cmd_handler(buf, ble_reply_fn);
            }
        }
        return 0;
    }
    return 0;
}

static int gatt_svr_chr_access_tx(uint16_t conn_handle, uint16_t attr_handle,
                                   struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return 0;
}

static const struct ble_gatt_chr_def gatt_svr_chrs[] = {
    {
        .uuid = &gatt_svr_chr_rx_uuid.u,
        .access_cb = gatt_svr_chr_access_rx,
        .arg = NULL,
        .descriptors = NULL,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
        .min_key_size = 0,
        .val_handle = NULL,
        .cpfd = NULL,
    },
    {
        .uuid = &gatt_svr_chr_tx_uuid.u,
        .access_cb = gatt_svr_chr_access_tx,
        .arg = NULL,
        .descriptors = NULL,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .min_key_size = 0,
        .val_handle = &s_tx_val_handle,
        .cpfd = NULL,
    },
    {
        .uuid = NULL,
        .access_cb = NULL,
        .arg = NULL,
        .descriptors = NULL,
        .flags = 0,
        .min_key_size = 0,
        .val_handle = NULL,
        .cpfd = NULL,
    }
};

static const struct ble_gatt_svc_def gatt_svr_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &gatt_svr_svc_uart_uuid.u,
        .includes = NULL,
        .characteristics = gatt_svr_chrs,
    },
    {
        .type = 0,
        .uuid = NULL,
        .includes = NULL,
        .characteristics = NULL,
    }
};

static int ble_gap_event(struct ble_gap_event *event, void *arg) {
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "BLE Connection %s (status=%d)",
                 event->connect.status == 0 ? "established" : "failed",
                 event->connect.status);
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
        } else {
            ble_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE Disconnected (reason=%d)", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        ble_advertise();
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated to %d bytes (channel=%d)",
                 event->mtu.value, event->mtu.channel_id);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_advertise();
        return 0;

    default:
        return 0;
    }
}

static void ble_advertise(void) {
    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    struct ble_hs_adv_fields rsp_fields;
    int rc;

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)s_device_name;
    fields.name_len = strlen(s_device_name);
    fields.name_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error setting adv fields: rc=%d", rc);
        return;
    }

    memset(&rsp_fields, 0, sizeof(rsp_fields));
    rsp_fields.uuids128 = (ble_uuid128_t *)&gatt_svr_svc_uart_uuid;
    rsp_fields.num_uuids128 = 1;
    rsp_fields.uuids128_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error setting scan response fields: rc=%d", rc);
    }

    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error starting advertising: rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "Advertising BLE service as '%s'...", s_device_name);
    }
}

static void ble_host_task(void *param) {
    (void)param;
    ESP_LOGI(TAG, "NimBLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_on_sync(void) {
    ESP_LOGI(TAG, "NimBLE host synchronized");
    s_ble_synced = true;
    ble_advertise();
}

static void ble_on_reset(int reason) {
    ESP_LOGE(TAG, "NimBLE host reset (reason=%d)", reason);
    s_ble_synced = false;
}

void ble_server_init(ble_cmd_callback_t cmd_handler) {
    s_cmd_handler = cmd_handler;
    load_ble_name_nvs();

    esp_err_t ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NimBLE port: %d", ret);
        return;
    }

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(s_device_name);

    int rc = ble_gatts_count_cfg(gatt_svr_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_count_cfg failed: %d", rc);
        return;
    }

    rc = ble_gatts_add_svcs(gatt_svr_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_add_svcs failed: %d", rc);
        return;
    }

    s_nimble_initialized = true;
    nimble_port_freertos_init(ble_host_task);
    ESP_LOGI(TAG, "BLE Server ready (Name: '%s', Nordic UART Service with MTU Chunking)", s_device_name);
}

const char *ble_server_get_name(void) {
    return s_device_name;
}

bool ble_server_set_name(const char *new_name) {
    if (new_name == NULL) {
        return false;
    }

    while (*new_name == ' ' || *new_name == '\t') {
        new_name++;
    }

    char clean[BLE_DEVICE_NAME_MAX_LEN + 1];
    size_t len = 0;
    for (const char *p = new_name; *p != '\0' && len < BLE_DEVICE_NAME_MAX_LEN; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x20 && c <= 0x7E) {
            clean[len++] = (char)c;
        }
    }
    while (len > 0 && clean[len - 1] == ' ') {
        len--;
    }
    clean[len] = '\0';

    if (len == 0) {
        return false;
    }

    strncpy(s_device_name, clean, BLE_DEVICE_NAME_MAX_LEN);
    s_device_name[BLE_DEVICE_NAME_MAX_LEN] = '\0';

    save_ble_name_nvs();

    if (s_nimble_initialized) {
        ble_svc_gap_device_name_set(s_device_name);
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE && s_ble_synced) {
            ble_gap_adv_stop();
            ble_advertise();
        }
    }

    ESP_LOGI(TAG, "BLE advertising name updated to '%s'", s_device_name);
    return true;
}

bool ble_server_is_connected(void) {
    return (s_conn_handle != BLE_HS_CONN_HANDLE_NONE);
}

void ble_server_send_notify(const char *message) {
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_val_handle == 0 || message == NULL) {
        return;
    }

    uint16_t mtu = ble_att_mtu(s_conn_handle);
    uint16_t max_payload = (mtu > 3) ? (mtu - 3) : 20;
    if (max_payload == 0) max_payload = 20;

    size_t total_len = strlen(message);
    size_t offset = 0;

    while (offset < total_len) {
        size_t chunk_len = total_len - offset;
        if (chunk_len > max_payload) {
            chunk_len = max_payload;
        }

        struct os_mbuf *om = ble_hs_mbuf_from_flat(message + offset, chunk_len);
        if (om != NULL) {
            int rc = ble_gatts_notify_custom(s_conn_handle, s_tx_val_handle, om);
            if (rc != 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        offset += chunk_len;
    }
}