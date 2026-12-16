#include "ble_bed.h"

#include <stdio.h>
#include <string.h>

#include "bedrest_config.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "bed_ble";

/* Reverie MotionSIGNATURE bed (from bedrest.js):
 * service        1b1d9641-b942-4da8-89cc-98e6a58fbd93
 * characteristic 6af87926-dc79-412e-a3e0-5f85c2d55de2
 *
 * BLE_UUID128_INIT fills value[] in little-endian order: ble_uuid_to_str()
 * prints value[15] first down to value[0], so the bytes below are the
 * canonical UUID reversed (LSB-first). Getting this backwards makes NimBLE
 * discover a different UUID than the bed advertises, and the bed replies ATT
 * "attribute not found" (surfaces as BLE_HS_EDONE) during service discovery.
 */
static const ble_uuid128_t BED_SERVICE_UUID =
    BLE_UUID128_INIT(0x93, 0xbd, 0x8f, 0xa5, 0xe6, 0x98, 0xcc, 0x89,
                     0xa8, 0x4d, 0x42, 0xb9, 0x41, 0x96, 0x1d, 0x1b);

static const ble_uuid128_t BED_CHAR_UUID =
    BLE_UUID128_INIT(0xe2, 0x5d, 0xd5, 0xc2, 0x85, 0x5f, 0xe0, 0xa3,
                     0x2e, 0x41, 0x79, 0xdc, 0x26, 0x79, 0xf8, 0x6a);

/* Notification frame layout (Reverie protocol, from bedrest.js):
 * 0x55 0x00 <head> <foot> <head_massage> <foot_massage> ... — the position
 * frame is at least this long before the four payload bytes are read. */
#define BED_FRAME_STATUS_MIN_LEN 9
/* Offsets of the four status payload bytes within the 0x55 0x00 frame
 * (after the two opcode bytes). */
#define BED_FRAME_POS_HEAD         2
#define BED_FRAME_POS_FOOT         3
#define BED_FRAME_POS_HEAD_MASSAGE 4
#define BED_FRAME_POS_FOOT_MASSAGE 5

/* State kept across callbacks. */
static struct {
    uint8_t mac[BEDREST_MAC_BYTES];
    /* Sized from the validated config limit (bedrest_config_label_valid), so
     * the strlcpy in bedrest_ble_start() can never truncate a real label. */
    char label[BEDREST_LABEL_MAX_LEN + 1];
    bool connected;
    uint16_t conn_handle;
    /** Attribute handle of the characteristic value we write to / subscribe on. */
    uint16_t char_vhandle;
    /** True when the bed advertises Write (with response) and commands must
     *  use write-with-response instead of the fire-and-forget variant. */
    bool char_write_rsp;
    /** Consecutive service-discovery failures on the current connection
     *  (the bed can reject the first READ GROUP right after connecting). */
    int svc_disc_retries;

    bedrest_status_cb_t on_status;
    void *user_ctx;
    bedrest_link_cb_t on_link;
} s_bed;

/* Largest notification we accept; longer frames are dropped rather than
 * truncated (bed frames are < 10 bytes, so this is generous headroom). */
#define BLE_NOTIFY_BUF_MAX 64

/** Parse one notification payload and dispatch it. */
static void parse_notification(const struct os_mbuf *om) {
    uint8_t data[BLE_NOTIFY_BUF_MAX];
    int len = OS_MBUF_PKTLEN(om);
    if (len <= 0 || (size_t)len > sizeof(data)) {
        return;
    }
    /* Single-mbuf notifications cover us: the bed frames are < 10 bytes.
     * Verify the first segment actually holds `len` bytes before copying,
     * so a fragmented notification can't read past the mbuf chain. */
    if (om->om_len < len) {
        ESP_LOGW(TAG, "Notification spans multiple mbufs; ignoring");
        return;
    }
    os_mbuf_copydata(om, 0, len, data);

    if ((size_t)len < 2) { /* every frame needs at least the two opcode bytes */
        return;
    }
    if (data[0] == 0x56) {
        /* Version string: log only. */
        ESP_LOGI(TAG, "Bed version: %.*s", len - 1, &data[1]);
    } else if (data[0] == 0x55 && data[1] == 0x00 &&
               (size_t)len >= BED_FRAME_STATUS_MIN_LEN) {
        /* Position/vibration frame: payload bytes follow the two opcode
         * bytes at fixed offsets. */
        bedrest_status_t status = {
            .head_pos = data[BED_FRAME_POS_HEAD],
            .foot_pos = data[BED_FRAME_POS_FOOT],
            .head_massage = data[BED_FRAME_POS_HEAD_MASSAGE],
            .foot_massage = data[BED_FRAME_POS_FOOT_MASSAGE],
        };
        if (s_bed.on_status != NULL) {
            s_bed.on_status(&status, s_bed.user_ctx);
        }
    } else if (data[0] == 0x55 && data[1] == 0x66) {
        ESP_LOGD(TAG, "Heartbeat");
    } else {
        ESP_LOGW(TAG, "Unknown notification (%d bytes)", len);
    }
}

/** True if a (little-endian) NimBLE address matches the reversed config MAC. */
static bool mac_reversed_eq(const uint8_t *nimble_addr, const uint8_t *config_mac) {
    for (size_t i = 0; i < BEDREST_MAC_BYTES; i++) {
        if (nimble_addr[i] != config_mac[BEDREST_MAC_BYTES - 1 - i]) {
            return false;
        }
    }
    return true;
}

static int gap_event_cb(struct ble_gap_event *event, void *arg);
static int svc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg);
static void start_svc_disc(uint16_t conn_handle);

/** Scan/disconnect helper: start looking for the bed again. */
static void start_scan(void) {
    struct ble_gap_disc_params disc_params = {
        .itvl = 80,   /* 0.625ms units -> 50ms interval */
        .window = 40, /* 25ms window */
        .filter_duplicates = 1,
    };
    /* duration_ms = BLE_HS_FOREVER; events arrive via the GAP callback. */
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER,
                          &disc_params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Scan start failed (%d)", rc);
    }
}

/** Subscribe for status frames on the bed characteristic, matching what the
 *  characteristic actually advertises. The bed's characteristic has props
 *  INDICATE|WRITE (0x28) — NOT notify — so a notify-only CCCD write leaves
 *  the bed silent and no position/massage updates ever reach MQTT. Write
 *  both bits when both are advertised; indications need an ATT confirmation
 *  from us, which NimBLE sends automatically once registered. */
static void subscribe_to_bed(uint16_t conn_handle, uint16_t val_handle,
                             uint8_t props) {
    bool want_notify = (props & BLE_GATT_CHR_PROP_NOTIFY) != 0;
    bool want_indicate = (props & BLE_GATT_CHR_PROP_INDICATE) != 0;
    if (!want_notify && !want_indicate) {
        ESP_LOGW(TAG, "Characteristic advertises neither notify nor indicate;"
                 " not subscribing");
        return;
    }
    /* NimBLE has one CCCD write per registration call; do both only when the
     * characteristic advertises both (not our bed's case). */
    if (want_notify) {
        int rc = ble_gattc_register_for_notification(conn_handle, val_handle);
        if (rc != 0) {
            ESP_LOGW(TAG, "Notify registration failed (%d)", rc);
        }
    }
    if (want_indicate) {
        int rc = ble_gattc_register_for_indication(conn_handle, val_handle);
        if (rc != 0) {
            ESP_LOGW(TAG, "Indicate registration failed (%d)", rc);
        }
    }
    ESP_LOGI(TAG, "Subscribed to bed status frames (notify=%d indicate=%d)",
             want_notify, want_indicate);
}

/** Characteristic discovery callback. */
static int char_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                        const struct ble_gatt_chr *chr, void *arg) {
    if (error->status != 0) {
        ESP_LOGW(TAG, "Characteristic discovery error (%d)", error->status);
        return 0;
    }
    if (chr == NULL) {
        /* Discovery finished without a match. */
        ESP_LOGW(TAG, "Bed characteristic not found");
        return 0;
    }
    s_bed.char_vhandle = chr->val_handle;
    ESP_LOGI(TAG, "Found bed characteristic (value handle %u, props 0x%02x)",
             chr->val_handle, chr->properties);
    if ((chr->properties & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE)) == 0) {
        ESP_LOGW(TAG,
                 "Characteristic has neither notify nor indicate bit; the bed "
                 "will not stream status frames over this link");
    }
    /* Writes without response are fire-and-forget at the ATT layer: if the
     * bed's stack does not accept them they vanish silently (the GATT write
     * still 'succeeds' locally). The bed README documents the characteristic
     * as accepting write *requests*, so use write-with-response when the
     * property says Write is supported, and fall back to no-rsp only for
     * write-no-rsp-only characteristics. */
    s_bed.char_write_rsp = (chr->properties & BLE_GATT_CHR_PROP_WRITE) != 0;
    subscribe_to_bed(conn_handle, chr->val_handle, chr->properties);
    return 1; /* Stop discovery. */
}

/** Start GATT service discovery on the connected bed. Called from the
 *  CONNECT event and retried after a failed attempt (the bed's controller
 *  occasionally rejects the first READ GROUP request right after a
 *  connection-parameter update; a short delay makes the retry succeed). */
static void start_svc_disc(uint16_t conn_handle) {
    int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &BED_SERVICE_UUID.u,
                                        svc_disc_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Service discovery failed to start (%d)", rc);
    }
}

/** Service discovery callback: then look for our characteristic inside it. */
static int svc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg) {
    if (error->status != 0) {
        ESP_LOGW(TAG, "Service discovery error (%d)", error->status);
        /* The bed's controller can reject the first READ GROUP right after
         * connecting (esp. with tight connection-interval requests); retry
         * once after a short settle delay before giving up. */
        if (s_bed.svc_disc_retries < 2) {
            s_bed.svc_disc_retries++;
            ESP_LOGI(TAG, "Retrying service discovery (%d)",
                     s_bed.svc_disc_retries);
            int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &BED_SERVICE_UUID.u,
                                                svc_disc_cb, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "Service discovery retry failed (%d)", rc);
            }
        } else {
            ESP_LOGE(TAG, "Service discovery keep failing; dropping link");
            s_bed.svc_disc_retries = 0;
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (svc == NULL) {
        ESP_LOGW(TAG, "Bed service not found");
        return 0;
    }
    s_bed.svc_disc_retries = 0;
    ESP_LOGI(TAG, "Found bed service (handles %u-%u)", svc->start_handle, svc->end_handle);
    int rc = ble_gattc_disc_chrs_by_uuid(conn_handle, svc->start_handle,
                                         svc->end_handle, &BED_CHAR_UUID.u,
                                         char_disc_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Characteristic discovery failed (%d)", rc);
    }
    return 1; /* Stop service discovery. */
}

/** GAP event handler: scan results, connect/disconnect, notifications. */
static int gap_event_cb(struct ble_gap_event *event, void *arg) {
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        /* Only interested in our bed's MAC. NimBLE stores addresses
         * little-endian; accept both byte orders so the Kconfig MAC can be
         * written either way. */
        if (memcmp(event->disc.addr.val, s_bed.mac, sizeof(s_bed.mac)) == 0 ||
            mac_reversed_eq(event->disc.addr.val, s_bed.mac)) {
            ESP_LOGI(TAG, "Found bed %s, connecting", s_bed.label);
            /* Stop discovery first: ble_gap_connect() while a scan is active
             * fails with BLE_HS_EBUSY (15). The scan restarts from the
             * CONNECT-failure or DISCONNECT handlers. */
            ble_gap_disc_cancel();
            struct ble_gap_conn_params conn_params = {
                .scan_itvl = 80,
                .scan_window = 40,
                .itvl_min = 24,  /* 30ms */
                .itvl_max = 40,  /* 50ms */
                .latency = 0,
                .supervision_timeout = 400, /* 4s */
            };
            int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &event->disc.addr,
                                     10000, &conn_params, gap_event_cb, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "Connect failed (%d)", rc);
            }
        }
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_bed.connected = true;
            s_bed.conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "Connected to bed %s", s_bed.label);
            if (s_bed.on_link != NULL) {
                s_bed.on_link(true, s_bed.user_ctx);
            }
            start_svc_disc(event->connect.conn_handle);
        } else {
            ESP_LOGW(TAG, "Connect failed (%d), rescanning", event->connect.status);
            /* Discovery was terminated before connecting; restart it. */
            start_scan();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        s_bed.connected = false;
        s_bed.char_vhandle = 0;
        s_bed.svc_disc_retries = 0;
        ESP_LOGW(TAG, "Disconnected from bed %s (%d), rescanning",
                 s_bed.label, event->disconnect.reason);
        if (s_bed.on_link != NULL) {
            s_bed.on_link(false, s_bed.user_ctx);
        }
        start_scan();
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
        if (event->notify_rx.attr_handle == s_bed.char_vhandle) {
            parse_notification(event->notify_rx.om);
        }
        return 0;

    default:
        return 0;
    }
}

static void nimble_host_task(void *param) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/** Host⇔controller sync completed: only now are HCI commands accepted. */
static void bedrest_sync_cb(void) {
    ESP_LOGI(TAG, "Host synced with controller; starting scan");
    start_scan();
}

esp_err_t bedrest_ble_start(const uint8_t bed_mac[6], const char *label,
                            bedrest_status_cb_t on_status, void *user_ctx,
                            bedrest_link_cb_t on_link) {
    /* The caller's buffer is BEDREST_MAC_BYTES (validated by
     * bedrest_config_mac_bytes); copy exactly the shared constant. */
    memcpy(s_bed.mac, bed_mac, sizeof(s_bed.mac));
    strlcpy(s_bed.label, label ? label : "bed", sizeof(s_bed.label));
    s_bed.on_status = on_status;
    s_bed.user_ctx = user_ctx;
    s_bed.on_link = on_link;

    int rc = nimble_port_init();
    if (rc != 0) {
        return ESP_FAIL;
    }

    /* Our scan must wait for host⇔controller sync; the SYNCED event arrives
     * via ble_hs_cfg.sync_cb. */
    ble_hs_cfg.sync_cb = bedrest_sync_cb;

    /* Identity address: the host reads it from the controller during startup
     * (ble_hs_startup_read_bd_addr), i.e. after sync — so do NOT call
     * ble_hs_util_ensure_addr() here; before sync it fails with ENOTSYNCED.
     * Advertisements use BLE_OWN_ADDR_PUBLIC, which is set by then. */
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(s_bed.label);

    xTaskCreate(nimble_host_task, "nimble_host", 4096, NULL, 5, NULL);

    /* The host is not synced with the controller yet (no BLE_HS_SYNCED event),
     * so any HCI call here — e.g. ble_gap_disc() — fails with ENOTSYNCED (-1).
     * Scanning must wait for the sync callback; see bedrest_sync_cb(). */
    return ESP_OK;
}

esp_err_t bedrest_ble_send(const uint8_t *packet, size_t len) {
    if (!s_bed.connected || s_bed.char_vhandle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The reference project's bring-up log used char-write-req and the bed
     * README says it accepts write requests; a no-rsp write can be silently
     * dropped by the peripheral even though it succeeds locally. Prefer a
     * response when supported, fall back to fire-and-forget otherwise. */
    if (s_bed.char_write_rsp) {
        return ble_gattc_write_flat(s_bed.conn_handle, s_bed.char_vhandle,
                                    packet, len, NULL, NULL);
    }
    return ble_gattc_write_no_rsp_flat(s_bed.conn_handle, s_bed.char_vhandle,
                                       packet, len);
}

bool bedrest_ble_connected(void) {
    return s_bed.connected;
}