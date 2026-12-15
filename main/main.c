/**
 * BedREST main entry point — boot orchestration only.
 *
 * Everything MQTT-related (topics, command dispatch, state publication, HA
 * discovery) lives in mqtt_service; motion latching in motion_control; the
 * BLE bed protocol glue in ble_bed. This file's job:
 *
 *   1. Load config from NVS (fail closed -> setup portal).
 *   2. Bring up WiFi STA with retries (exhausted -> setup portal).
 *   3. Start MQTT, then BLE against the configured bed MAC.
 *   4. Forward BLE status/link events into mqtt_service.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"

#include "bedrest_protocol.h"
#include "ble_bed.h"
#include "motion_control.h"
#include "mqtt_service.h"
#include "ota_update.h"
#include "util.h"
#include "config_store.h"
#include "portal.h"

static const char *TAG = "bedrest";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_GIVEUP_BIT BIT1

/* Number of failed STA connect attempts before falling back to the portal. */
#define WIFI_MAX_RETRIES 5

static EventGroupHandle_t s_wifi_events;
static bedrest_config_t s_cfg;
/** Consecutive STA connect failures; reset on every successful IP lease. */
static int s_connect_failures;
/** Set once the initial STA connection succeeds. The give-up-to-portal
 *  budget only applies before that: afterwards a disconnect means a transient
 *  AP outage and we must keep retrying forever, not strand the bridge. */
static bool s_wifi_established;

/* ---- WiFi (STA) ---- */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connect_failures++;
        /* Only the initial-connection phase gives up: exhausting the budget
         * there means the credentials/AP are wrong, so fall back to the setup
         * portal. Once established, retry indefinitely (the counter is reset
         * on GOT_IP, so it counts consecutive failures only). */
        if (!s_wifi_established && s_connect_failures >= WIFI_MAX_RETRIES) {
            ESP_LOGW(TAG, "WiFi connect failed %d times; entering setup portal",
                     s_connect_failures);
            xEventGroupSetBits(s_wifi_events, WIFI_GIVEUP_BIT); /* give up */
            return;
        }
        if (s_wifi_established) {
            ESP_LOGW(TAG, "WiFi disconnected; retrying (%d consecutive failures)",
                     s_connect_failures);
        } else {
            ESP_LOGW(TAG, "WiFi disconnected (attempt %d/%d), retrying",
                     s_connect_failures, WIFI_MAX_RETRIES);
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_connect_failures = 0; /* fresh budget after every successful lease */
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        ip_event_got_ip_t *ip_evt = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&ip_evt->ip_info.ip));
    }
}

/**
 * Try to connect to the configured AP. Returns true on success; on failure
 * the wifi driver is left stopped so the caller can switch to SoftAP mode.
 */
static bool wifi_start_sta(void) {
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t wi, ie;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &wi));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &ie));

    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, s_cfg.ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, s_cfg.pass, sizeof(wc.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to WiFi '%s'...", s_cfg.ssid);
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events,
                                           WIFI_CONNECTED_BIT | WIFI_GIVEUP_BIT,
                                           pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_CONNECTED_BIT) {
        s_wifi_established = true; /* from now on, never give up on disconnects */
        return true;
    }

    /* Failed: stop the STA; the driver stays initialized so the portal can
     * switch it to SoftAP mode without a deinit/init cycle. */
    esp_wifi_stop();
    return false;
}

/* ---- BLE callbacks -> MQTT service ---- */

/** BLE status callback: forward the bed's reported state for publishing. */
static void on_bed_status(const bedrest_status_t *st, void *ctx) {
    (void)ctx;
    mqtt_publish_bed_status(st);
}

/** BLE link callback: availability reflects bed connectivity. */
static void on_bed_link(bool connected, void *ctx) {
    (void)ctx;
    mqtt_publish_availability(connected);
}

/* ---- main ---- */
void app_main(void) {
    ESP_ERROR_CHECK(bedrest_config_nvs_init());

    /* Commit the running OTA image. After esp_https_ota() writes a new slot
     * it stays PENDING_VERIFY; if we crash-loop before reaching this point,
     * the bootloader rolls back to the previous slot (CONFIG_BOOTLOADER_APP-
     * ROLLBACK_ENABLE). Marking valid as the first thing app_main does means
     * rollback only triggers on boot-level failures — a later MQTT/BLE outage
     * is recoverable in place, not something that should wipe the update. */
    esp_err_t rollback_err = esp_ota_mark_app_valid_cancel_rollback();
    if (rollback_err != ESP_OK && rollback_err != ESP_ERR_NOT_FOUND) {
        /* ESP_ERR_NOT_FOUND: first boot of a factory/USB-flashed image with
         * no OTA sequence in progress — nothing to commit, not an error. */
        ESP_LOGW(TAG, "Could not commit OTA image: %s",
                 esp_err_to_name(rollback_err));
    }

    if (!bedrest_config_load(&s_cfg)) {
        ESP_LOGW(TAG, "No valid configuration stored; starting setup portal");
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(bedrest_portal_start());
        return; /* portal task reboots us after save */
    }

    /* Log the broker host only: mqtt_uri may carry embedded credentials
     * (mqtt://user:***@host) and must not end up in serial logs. Sized to
     * the configured URI limit so strlcpy below can never truncate. */
    char uri_host[BEDREST_MQTT_URI_MAX_LEN + 1];
    strlcpy(uri_host, s_cfg.mqtt_uri, sizeof(uri_host));
    char *scheme = strstr(uri_host, "://");
    if (scheme != NULL) {
        scheme += 3;
        char *at = strchr(scheme, '@');
        if (at != NULL) {
            *at = '\0'; /* strip user:pass */
        }
        strlcpy(uri_host, scheme, sizeof(uri_host));
    }
    /* OTA feed: fixed base URL (+ optional token) from NVS; empty disables
     * update checks. The token never reaches the logs. */
    bedrest_ota_init(s_cfg.ota_url_base, s_cfg.ota_token);
    if (bedrest_ota_enabled()) {
        char ota_host[BEDREST_OTA_URL_BASE_MAX_LEN + 1];
        strlcpy(ota_host, s_cfg.ota_url_base, sizeof(ota_host));
        char *osheme = strstr(ota_host, "://");
        if (osheme != NULL) {
            osheme += 3;
            char *oslash = strchr(osheme, '/');
            if (oslash != NULL) {
                *oslash = '\0';
            }
            ESP_LOGI(TAG, "OTA enabled; release host '%s'", osheme);
        }
    } else {
        ESP_LOGI(TAG, "OTA disabled (no ota_url_base configured)");
    }

    ESP_LOGI(TAG, "Loaded config: ssid='%s' mqtt_host='%s' bed=%s label='%s'",
             s_cfg.ssid, uri_host, s_cfg.bed_mac, s_cfg.label);

    if (!wifi_start_sta()) {
        ESP_LOGW(TAG, "Falling back to setup portal");
        /* bedrest_portal_start() creates the AP netif and switches to AP mode. */
        ESP_ERROR_CHECK(bedrest_portal_start());
        return;
    }

    /* Retry instead of stranding the device: a failed client init/start is
     * usually transient (memory pressure) or a broker URI problem the user
     * can fix via the portal after re-provisioning. Either way, keeping
     * retrying beats sitting idle until the next power cycle. BLE starts
     * only after MQTT is up so the availability callback always has a
     * client to publish to. */
    while (!mqtt_service_start(s_cfg.label, s_cfg.mqtt_uri, s_cfg.mqtt_user,
                               s_cfg.mqtt_pass)) {
        ESP_LOGE(TAG, "MQTT service failed to start; retrying in 30s");
        vTaskDelay(pdMS_TO_TICKS(30000));
    }

    uint8_t mac[BEDREST_MAC_BYTES];
    if (!bedrest_config_mac_bytes(&s_cfg, mac)) {
        ESP_LOGE(TAG, "Invalid bed MAC: '%s'", s_cfg.bed_mac);
        return;
    }

    /* A BLE fault (e.g. controller sync failure) must not brick the whole
     * device into a reboot loop: log it and keep MQTT/HA running so the rest
     * of the system still works and the failure is visible in logs. */
    esp_err_t ble_rc = bedrest_ble_start(mac, s_cfg.label, on_bed_status,
                                         NULL, on_bed_link);
    if (ble_rc != ESP_OK) {
        ESP_LOGE(TAG, "BLE failed to start (%s); continuing without bed link",
                 esp_err_to_name(ble_rc));
    }

    ESP_LOGI(TAG, "BedREST %s (%s) up for bed '%s'",
             BEDREST_FIRMWARE_VERSION, BEDREST_GIT_COMMIT, s_cfg.label);
}
