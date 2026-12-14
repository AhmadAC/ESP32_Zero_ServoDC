#include "ble_link.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "cmd.h"
#include "hid_mouse.h"
#include "store.h"

void ble_store_config_init(void);

static const char *TAG = "BLE";

#define MAX_LINKS 4
#define RX_BUF 160
#define TX_LINE_MAX 200

// Nordic UART Service 6e400001-b5a3-f393-e0a9-e50e24dcca9e (little-endian bytes)
static const ble_uuid128_t NUS_SVC_UUID = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                                                           0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t NUS_RX_UUID = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                                                          0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t NUS_TX_UUID = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                                                          0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);
static const ble_uuid16_t HID_SVC_UUID16 = BLE_UUID16_INIT(0x1812);

typedef struct {
    bool used;
    uint16_t handle;
    volatile bool nus_sub;
    volatile bool hid_sub;
    uint16_t rx_len;
    char rx[RX_BUF];
} link_t;

typedef struct {
    int16_t conn;
    char text[TX_LINE_MAX];
} tx_item_t;

static link_t s_links[MAX_LINKS];
static uint16_t s_nus_tx_handle;
static uint16_t s_hid_rpt_handle;
static uint8_t s_own_addr_type;
static bool s_synced = false;
static char s_name[BLE_NAME_MAX + 1] = DEFAULT_BLE_NAME;
static QueueHandle_t s_tx_queue;

static const uint8_t ZERO_REPORT[5] = {0};

// ---- link table -----------------------------------------------------------------
static link_t *link_find(uint16_t handle)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].handle == handle) return &s_links[i];
    }
    return NULL;
}

static link_t *link_add(uint16_t handle)
{
    link_t *l = link_find(handle);
    if (l) return l;
    for (int i = 0; i < MAX_LINKS; i++) {
        if (!s_links[i].used) {
            memset(&s_links[i], 0, sizeof(link_t));
            s_links[i].used = true;
            s_links[i].handle = handle;
            return &s_links[i];
        }
    }
    return NULL;
}

static void link_remove(uint16_t handle)
{
    link_t *l = link_find(handle);
    if (l) l->used = false;
}

// ---- NUS (text commands) ----------------------------------------------------------
static void ble_reply(void *ctx, const char *line)
{
    ble_link_send_line((int)((intptr_t)ctx - 1), line);
}

static void nus_feed(link_t *l, const uint8_t *d, uint16_t n)
{
    for (uint16_t i = 0; i < n; i++) {
        char b = (char)d[i];
        if (b == '\n' || b == '\r') {
            if (l->rx_len) {
                l->rx[l->rx_len] = 0;
                cmd_post(l->rx, ble_reply, (void *)((intptr_t)l->handle + 1));
                l->rx_len = 0;
            }
        } else if (l->rx_len < RX_BUF - 1) {
            l->rx[l->rx_len++] = b;
        }
    }
}

static int nus_rx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    link_t *l = link_find(conn);
    if (!l) return BLE_ATT_ERR_UNLIKELY;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t buf[RX_BUF];
    if (len > sizeof(buf)) len = sizeof(buf);
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, NULL) != 0) return BLE_ATT_ERR_UNLIKELY;
    nus_feed(l, buf, len);
    return 0;
}

static int nus_tx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)ctxt; (void)arg;
    return 0;   // notify only
}

void ble_link_send_line(int conn, const char *line)
{
    if (!s_tx_queue || !line) return;
    tx_item_t it;
    it.conn = (int16_t)conn;
    size_t n = strlen(line);
    if (n > TX_LINE_MAX - 2) n = TX_LINE_MAX - 2;
    memcpy(it.text, line, n);
    it.text[n] = '\n';
    it.text[n + 1] = 0;
    xQueueSend(s_tx_queue, &it, pdMS_TO_TICKS(50));
}

static int notify_bytes(uint16_t conn, uint16_t attr, const uint8_t *d, uint16_t len)
{
    for (int attempt = 0; attempt < 25; attempt++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(d, len);
        if (!om) { vTaskDelay(pdMS_TO_TICKS(8)); continue; }
        int rc = ble_gatts_notify_custom(conn, attr, om);   // consumes om
        if (rc == 0) return 0;
        if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY) return rc;
        vTaskDelay(pdMS_TO_TICKS(8));
    }
    return BLE_HS_ENOMEM;
}

static void send_to_link(link_t *l, const char *text, size_t len)
{
    uint16_t mtu = ble_att_mtu(l->handle);
    size_t chunk = mtu > 23 ? (size_t)(mtu - 3) : 20;
    if (chunk > 180) chunk = 180;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off < chunk ? len - off : chunk;
        if (notify_bytes(l->handle, s_nus_tx_handle, (const uint8_t *)text + off, (uint16_t)n) != 0) return;
        off += n;
        vTaskDelay(pdMS_TO_TICKS(3));
    }
}

static void tx_task(void *arg)
{
    (void)arg;
    tx_item_t it;
    for (;;) {
        if (xQueueReceive(s_tx_queue, &it, portMAX_DELAY) != pdTRUE) continue;
        size_t len = strlen(it.text);
        for (int i = 0; i < MAX_LINKS; i++) {
            link_t *l = &s_links[i];
            if (!l->used || !l->nus_sub) continue;
            if (it.conn >= 0 && l->handle != (uint16_t)it.conn) continue;
            send_to_link(l, it.text, len);
        }
    }
}

// ---- HID over GATT --------------------------------------------------------------------
enum { H_INFO, H_MAP, H_CTRL, H_PROTO, H_REPORT, H_REPREF, H_BATT, H_MANUF, H_PNP };

static int hid_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr;
    int which = (int)(intptr_t)arg;
    bool read = (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR || ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC);
    if (!read) return 0;   // control point / protocol mode writes are accepted and ignored

    int rc = 0;
    switch (which) {
        case H_INFO: {
            static const uint8_t info[4] = {0x11, 0x01, 0x00, 0x02};   // bcdHID 1.11, no country, normally connectable
            rc = os_mbuf_append(ctxt->om, info, sizeof(info));
            break;
        }
        case H_MAP: {
            size_t n;
            const uint8_t *d = hid_report_desc(&n);
            rc = os_mbuf_append(ctxt->om, d, n);
            break;
        }
        case H_PROTO: {
            static const uint8_t mode = 1;   // report protocol
            rc = os_mbuf_append(ctxt->om, &mode, 1);
            break;
        }
        case H_REPORT:
            rc = os_mbuf_append(ctxt->om, ZERO_REPORT, sizeof(ZERO_REPORT));
            break;
        case H_REPREF: {
            static const uint8_t ref[2] = {0x00, 0x01};   // report id 0, input report
            rc = os_mbuf_append(ctxt->om, ref, sizeof(ref));
            break;
        }
        case H_BATT: {
            static const uint8_t level = 100;
            rc = os_mbuf_append(ctxt->om, &level, 1);
            break;
        }
        case H_MANUF: {
            static const char m[] = "Espressif";
            rc = os_mbuf_append(ctxt->om, m, sizeof(m) - 1);
            break;
        }
        case H_PNP: {
            static const uint8_t pnp[7] = {0x02, 0x3A, 0x30, 0x01, 0x00, 0x00, 0x01};   // USB-IF, VID 0x303A
            rc = os_mbuf_append(ctxt->om, pnp, sizeof(pnp));
            break;
        }
        default:
            return BLE_ATT_ERR_UNLIKELY;
    }
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static struct ble_gatt_dsc_def HID_REPORT_DSCS[] = {
    {
        .uuid = BLE_UUID16_DECLARE(0x2908),
        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_REPREF,
    },
    {0},
};

static const struct ble_gatt_chr_def NUS_CHRS[] = {
    {
        .uuid = &NUS_RX_UUID.u,
        .access_cb = nus_rx_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &NUS_TX_UUID.u,
        .access_cb = nus_tx_access,
        .val_handle = &s_nus_tx_handle,
        .flags = BLE_GATT_CHR_F_NOTIFY,
    },
    {0},
};

static const struct ble_gatt_chr_def HID_CHRS[] = {
    {
        .uuid = BLE_UUID16_DECLARE(0x2A4A),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_INFO,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
    },
    {
        .uuid = BLE_UUID16_DECLARE(0x2A4B),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_MAP,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
    },
    {
        .uuid = BLE_UUID16_DECLARE(0x2A4C),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_CTRL,
        .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = BLE_UUID16_DECLARE(0x2A4E),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_PROTO,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = BLE_UUID16_DECLARE(0x2A4D),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_REPORT,
        .val_handle = &s_hid_rpt_handle,
        .descriptors = HID_REPORT_DSCS,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
    },
    {0},
};

static const struct ble_gatt_chr_def BATT_CHRS[] = {
    {
        .uuid = BLE_UUID16_DECLARE(0x2A19),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_BATT,
        .flags = BLE_GATT_CHR_F_READ,
    },
    {0},
};

static const struct ble_gatt_chr_def DIS_CHRS[] = {
    {
        .uuid = BLE_UUID16_DECLARE(0x2A29),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_MANUF,
        .flags = BLE_GATT_CHR_F_READ,
    },
    {
        .uuid = BLE_UUID16_DECLARE(0x2A50),
        .access_cb = hid_access,
        .arg = (void *)(intptr_t)H_PNP,
        .flags = BLE_GATT_CHR_F_READ,
    },
    {0},
};

static const struct ble_gatt_svc_def GATT_SVCS[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &NUS_SVC_UUID.u,
        .characteristics = NUS_CHRS,
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x1812),
        .characteristics = HID_CHRS,
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180F),
        .characteristics = BATT_CHRS,
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = DIS_CHRS,
    },
    {0},
};

bool ble_link_hid_connected(void)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].hid_sub) return true;
    }
    return false;
}

bool ble_link_hid_send(const uint8_t *report, size_t len)
{
    bool any = false;
    for (int i = 0; i < MAX_LINKS; i++) {
        link_t *l = &s_links[i];
        if (!l->used || !l->hid_sub) continue;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(report, (uint16_t)len);
        if (!om) continue;
        if (ble_gatts_notify_custom(l->handle, s_hid_rpt_handle, om) == 0) any = true;
    }
    return any;
}

// ---- GAP ------------------------------------------------------------------------------------
static int gap_event(struct ble_gap_event *ev, void *arg);

static void adv_start(void)
{
    if (!s_synced) return;

    struct ble_hs_adv_fields f;
    memset(&f, 0, sizeof(f));
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.appearance = 0x03C2;   // HID mouse
    f.appearance_is_present = 1;
    f.uuids16 = &HID_SVC_UUID16;
    f.num_uuids16 = 1;
    f.uuids16_is_complete = 1;
    f.uuids128 = (ble_uuid128_t *)&NUS_SVC_UUID;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&f);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields r;
    memset(&r, 0, sizeof(r));
    r.name = (uint8_t *)s_name;
    r.name_len = (uint8_t)strlen(s_name);
    r.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&r);
    if (rc != 0) {
        ESP_LOGE(TAG, "scan-rsp fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof(p));
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "adv start rc=%d", rc);
    }
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (ev->connect.status == 0) {
                link_add(ev->connect.conn_handle);
                ESP_LOGI(TAG, "connected (handle %d)", ev->connect.conn_handle);
            }
            adv_start();   // keep advertising so a second device (PC + phone) can connect
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            link_remove(ev->disconnect.conn.conn_handle);
            ESP_LOGI(TAG, "disconnected (reason %d)", ev->disconnect.reason);
            adv_start();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            adv_start();
            break;
        case BLE_GAP_EVENT_SUBSCRIBE: {
            link_t *l = link_find(ev->subscribe.conn_handle);
            if (l) {
                if (ev->subscribe.attr_handle == s_nus_tx_handle) l->nus_sub = ev->subscribe.cur_notify;
                if (ev->subscribe.attr_handle == s_hid_rpt_handle) l->hid_sub = ev->subscribe.cur_notify;
            }
            break;
        }
        case BLE_GAP_EVENT_REPEAT_PAIRING:
            // The PC forgot us but we still hold an old key: drop it and let pairing restart.
            if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        case BLE_GAP_EVENT_ENC_CHANGE:
            ESP_LOGI(TAG, "link encryption status=%d", ev->enc_change.status);
            break;
        case BLE_GAP_EVENT_MTU:
            ESP_LOGI(TAG, "MTU %d", ev->mtu.value);
            break;
        default:
            break;
    }
    return 0;
}

static void on_reset(int reason)
{
    s_synced = false;
    ESP_LOGE(TAG, "host reset, reason=%d", reason);
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    adv_start();
    ESP_LOGI(TAG, "advertising as '%s'", s_name);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// ---- public API ----------------------------------------------------------------------------------
const char *ble_link_get_name(void)
{
    return s_name;
}

void ble_link_set_name(const char *name)
{
    strlcpy(s_name, name, sizeof(s_name));
    ble_svc_gap_device_name_set(s_name);
    if (s_synced) {
        ble_gap_adv_stop();
        adv_start();
    }
}

void ble_link_clear_bonds(void)
{
    ble_store_clear();
}

void ble_link_init(const char *name)
{
    strlcpy(s_name, name, sizeof(s_name));
    s_tx_queue = xQueueCreate(32, sizeof(tx_item_t));
    xTaskCreate(tx_task, "ble_tx", 3072, NULL, 4, NULL);

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;   // "Just Works" pairing
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(GATT_SVCS));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(GATT_SVCS));

    ble_svc_gap_device_name_set(s_name);
    ble_svc_gap_device_appearance_set(0x03C2);
    ble_store_config_init();

    nimble_port_freertos_init(host_task);
}
