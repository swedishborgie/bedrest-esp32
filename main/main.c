/**
 * BedREST ESP32-S3 firmware: one controller per Reverie MotionSIGNATURE bed.
 *
 * - Connects to the bed over BLE (NimBLE)
 * - Publishes status to MQTT and accepts commands over MQTT
 * - First boot (or after config erase) runs a captive-portal setup wizard
 *   over an open SoftAP; credentials are stored in NVS, not compiled in.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "bedrest_protocol.h"
#include "ble_bed.h"
#include "config_store.h"
#include "portal.h"

static const char *TAG = "bedrest";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_GIVEUP_BIT BIT1

/* Number of failed STA connect attempts before falling back to the portal. */
#define WIFI_MAX_RETRIES 5

static EventGroupHandle_t s_wifi_events;
static bedrest_config_t s_cfg;
static int s_connect_failures;

/* ---- WiFi (STA) ---- */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (++s_connect_failures >= WIFI_MAX_RETRIES) {
            ESP_LOGW(TAG, "WiFi connect failed %d times; entering setup portal",
                     s_connect_failures);
            xEventGroupSetBits(s_wifi_events, WIFI_GIVEUP_BIT); /* give up */
            return;
        }
        ESP_LOGW(TAG, "WiFi disconnected (attempt %d/%d), retrying",
                 s_connect_failures, WIFI_MAX_RETRIES);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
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
        return true;
    }

    /* Failed: stop the STA; the driver stays initialized so the portal can
     * switch it to SoftAP mode without a deinit/init cycle. */
    esp_wifi_stop();
    return false;
}

/* ---- MQTT ---- */
static esp_mqtt_client_handle_t s_mqtt;
static void mqtt_publish_cmd_response(const char *cmd, bool success) {
    if (s_mqtt == NULL) {
        return;
    }
    char resp[80];
    int n = snprintf(resp, sizeof(resp),
                     "{\"cmd\":\"%s\",\"success\":%s}", cmd, success ? "true" : "false");
    char topic[64];
    snprintf(topic, sizeof(topic), "bedrest/%s/cmd/response", s_cfg.label);
    esp_mqtt_client_publish(s_mqtt, topic, resp, n, 0, 0);
}
static void handle_command(const char *cmd_name, const char *arg_hex) {
    uint8_t packet[BEDREST_CMD_MAX_LEN];
    size_t len = 0;
    if (arg_hex && arg_hex[0]) {
        uint32_t value = (uint32_t)strtoul(arg_hex, NULL, 16);
        len = bedrest_encode_arg(cmd_name, value, packet, sizeof(packet));
    } else {
        len = bedrest_encode_fixed(cmd_name, packet, sizeof(packet));
    }
    if (len == 0) {
        ESP_LOGW(TAG, "Unknown/invalid command: %s %s", cmd_name, arg_hex ? arg_hex : "");
        mqtt_publish_cmd_response(cmd_name, false);
        return;
    }
    esp_err_t err = bedrest_ble_send(packet, len);
    ESP_LOGI(TAG, "Command %s (%u bytes) -> %s", cmd_name, (unsigned)len,
             esp_err_to_name(err));
    mqtt_publish_cmd_response(cmd_name, err == ESP_OK);
}
static void on_bed_status(const bedrest_status_t *st, void *ctx) {
    if (s_mqtt == NULL) {
        return;
    }
    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "{\"head_pos\":%u,\"foot_pos\":%u,"
                     "\"head_massage\":%u,\"foot_massage\":%u}",
                     st->head_pos, st->foot_pos, st->head_massage, st->foot_massage);
    char topic[64];
    snprintf(topic, sizeof(topic), "bedrest/%s/status", s_cfg.label);
    esp_mqtt_client_publish(s_mqtt, topic, buf, n, 0, 0);
}
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t ev = event_data;
    switch (event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        s_mqtt = ev->client;
        {
            char topic[64];
            snprintf(topic, sizeof(topic), "bedrest/%s/cmd", s_cfg.label);
            esp_mqtt_client_subscribe(s_mqtt, topic, 0);
        }
        break;
    case MQTT_EVENT_DATA: {
        /* Payload: {"cmd":"headup"} or {"cmd":"headposition","arg":"32"} */
        char data[128];
        int copy = ev->data_len < (int)sizeof(data) - 1
                       ? ev->data_len : (int)sizeof(data) - 1;
        memcpy(data, ev->data, copy);
        data[copy] = '\0';
        cJSON *root = cJSON_Parse(data);
        if (root == NULL) {
            break;
        }
        cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
        cJSON *arg = cJSON_GetObjectItemCaseSensitive(root, "arg");
        if (cJSON_IsString(cmd)) {
            handle_command(cmd->valuestring,
                           (arg && cJSON_IsString(arg)) ? arg->valuestring : NULL);
        }
        cJSON_Delete(root);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_mqtt = NULL;
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    default:
        break;
    }
}
static void mqtt_start(void) {
    esp_mqtt_client_config_t cfg = {0};
    cfg.broker.address.uri = s_cfg.mqtt_uri;
    if (strlen(s_cfg.mqtt_user) > 0) {
        cfg.credentials.username = s_cfg.mqtt_user;
        cfg.credentials.authentication.password = s_cfg.mqtt_pass;
    }
    s_mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

/* ---- main ---- */
void app_main(void) {
    ESP_ERROR_CHECK(bedrest_config_nvs_init());

    if (!bedrest_config_load(&s_cfg)) {
        ESP_LOGW(TAG, "No valid configuration stored; starting setup portal");
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(bedrest_portal_start());
        return; /* portal task reboots us after save */
    }

    ESP_LOGI(TAG, "Loaded config: ssid='%s' mqtt='%s' bed=%s label='%s'",
             s_cfg.ssid, s_cfg.mqtt_uri, s_cfg.bed_mac, s_cfg.label);

    if (!wifi_start_sta()) {
        ESP_LOGW(TAG, "Falling back to setup portal");
        /* bedrest_portal_start() creates the AP netif and switches to AP mode. */
        ESP_ERROR_CHECK(bedrest_portal_start());
        return;
    }

    mqtt_start();

    uint8_t mac[6];
    if (!bedrest_config_mac_bytes(&s_cfg, mac)) {
        ESP_LOGE(TAG, "Invalid bed MAC: '%s'", s_cfg.bed_mac);
        return;
    }

    ESP_ERROR_CHECK(bedrest_ble_start(mac, s_cfg.label, on_bed_status, NULL));

    ESP_LOGI(TAG, "BedREST %s (%s) up for bed '%s'",
             BEDREST_FIRMWARE_VERSION, BEDREST_GIT_COMMIT, s_cfg.label);
}
