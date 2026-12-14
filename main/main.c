/**
 * BedREST ESP32-S3 firmware: one controller per Reverie MotionSIGNATURE bed.
 *
 * - Connects to the bed over BLE (NimBLE)
 * - Publishes status to MQTT and accepts commands over MQTT
 * - First boot (or after config erase) runs a captive-portal setup wizard
 *   over an open SoftAP; credentials are stored in NVS, not compiled in.
 */
#include <inttypes.h>
#include <stdarg.h>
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
#include "motion_control.h"
#include "ota_update.h"
#include "util.h"
#include "config_store.h"
#include "ha_discovery.h"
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

/* Largest command payload we accept; oversized or fragmented messages are
 * rejected rather than reassembled (see MQTT_EVENT_DATA below). */
#define CMD_MAX_LEN 192

/* Topic buffer sizing: every topic is built from the validated label
 * (<= BEDREST_LABEL_MAX_LEN chars) plus a fixed prefix/suffix, so each buffer
 * is sized as label + literal overhead + slack. The fmt_or_fail checks at
 * build time still guard against future length changes. */
#define TOPIC_LABEL_LEN (BEDREST_LABEL_MAX_LEN + 1)
#define TOPIC_BASE_LEN  (sizeof("bedrest/") - 1 + TOPIC_LABEL_LEN)
#define TOPIC_STATE_LEN (TOPIC_BASE_LEN + sizeof("/state/") - 1 + 16)

static char s_topic_base[TOPIC_BASE_LEN]; /* bedrest/<label> */
static char s_topic_cmd[TOPIC_BASE_LEN + sizeof("/cmd")];
static char s_topic_resp[TOPIC_BASE_LEN + sizeof("/cmd/response")];
static char s_topic_avail[TOPIC_BASE_LEN + sizeof("/availability")];
static char s_topic_status[TOPIC_BASE_LEN + sizeof("/status")];
static char s_topic_state_head_pos[TOPIC_STATE_LEN];
static char s_topic_state_foot_pos[TOPIC_STATE_LEN];
static char s_topic_state_head_massage[TOPIC_STATE_LEN];
static char s_topic_state_foot_massage[TOPIC_STATE_LEN];
/* OTA state topics (HA-facing): current/latest version + install progress. */
static char s_topic_state_firmware_ver[TOPIC_STATE_LEN];
static char s_topic_state_latest_ver[TOPIC_STATE_LEN];
static char s_topic_state_ota_progress[TOPIC_STATE_LEN];

/** Format into buf, failing loudly on truncation. Topic buffers are sized
 *  for the max label (31 chars) + longest suffix; this check exists so a
 *  future label-length change can't silently produce truncated topics. */
static bool fmt_or_fail(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= size) {
        ESP_LOGE(TAG, "Topic buffer too small (%zu): truncation avoided", size);
        return false;
    }
    return true;
}

static bool mqtt_topics_init(void) {
    bool ok = fmt_or_fail(s_topic_base, sizeof(s_topic_base), "bedrest/%s",
                          s_cfg.label);
    ok &= fmt_or_fail(s_topic_cmd, sizeof(s_topic_cmd), "%s/cmd", s_topic_base);
    ok &= fmt_or_fail(s_topic_resp, sizeof(s_topic_resp), "%s/cmd/response",
                      s_topic_base);
    ok &= fmt_or_fail(s_topic_avail, sizeof(s_topic_avail), "%s/availability",
                      s_topic_base);
    ok &= fmt_or_fail(s_topic_status, sizeof(s_topic_status), "%s/status",
                      s_topic_base);
    ok &= fmt_or_fail(s_topic_state_head_pos, sizeof(s_topic_state_head_pos),
                      "%s/state/head_pos", s_topic_base);
    ok &= fmt_or_fail(s_topic_state_foot_pos, sizeof(s_topic_state_foot_pos),
                      "%s/state/foot_pos", s_topic_base);
    ok &= fmt_or_fail(s_topic_state_head_massage,
                      sizeof(s_topic_state_head_massage), "%s/state/head_massage",
                      s_topic_base);
    ok &= fmt_or_fail(s_topic_state_foot_massage,
                      sizeof(s_topic_state_foot_massage),
                      "%s/state/foot_massage", s_topic_base);
    ok &= fmt_or_fail(s_topic_state_firmware_ver,
                      sizeof(s_topic_state_firmware_ver),
                      "%s/state/firmware_version", s_topic_base);
    ok &= fmt_or_fail(s_topic_state_latest_ver,
                      sizeof(s_topic_state_latest_ver),
                      "%s/state/latest_version", s_topic_base);
    ok &= fmt_or_fail(s_topic_state_ota_progress,
                      sizeof(s_topic_state_ota_progress),
                      "%s/state/ota_progress", s_topic_base);
    return ok;
}

static void mqtt_publish_retained(const char *topic, const char *payload) {
    if (s_mqtt == NULL) {
        return;
    }
    esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 0, 1);
}

/** Publish a command ack/error on cmd/response (retained per command name is
 *  not possible with one topic; we publish non-retained and rely on HA's
 *  event/log visibility plus state feedback for confirmation).
 *
 *  Built with cJSON so attacker-controlled command names/errors can never
 *  break out of their JSON string. Returns false if the response could not
 *  be serialized (nothing is published in that case). */
static bool mqtt_publish_cmd_response(const char *cmd, bool ok, const char *error) {
    if (s_mqtt == NULL) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return false;
    }
    cJSON_AddItemToObject(root, "cmd", cJSON_CreateString(cmd != NULL ? cmd : "?"));
    cJSON_AddBoolToObject(root, "ok", ok);
    if (error != NULL) {
        cJSON_AddStringToObject(root, "error", error);
    }
    char *resp = cJSON_PrintUnformatted(root);
    bool sent = false;
    if (resp != NULL) {
        /* Publish exactly the serialized bytes; passing 0 lets esp-mqtt
         * strlen it, which is safe because cJSON NUL-terminates. */
        sent = esp_mqtt_client_publish(s_mqtt, s_topic_resp, resp, 0, 0, 0) >= 0;
        free(resp);
    }
    cJSON_Delete(root);
    return sent;
}

/** Publish availability online/offline (retained). */
static void mqtt_publish_availability(bool online) {
    mqtt_publish_retained(s_topic_avail, online ? "online" : "offline");
}



/* ---- OTA state (HA-facing) ---- */

/** Republish the OTA progress sensor only when the percent changes by at
 *  least this much, so a long download doesn't flood the broker. */
#define OTA_PROGRESS_PUBLISH_STEP 5
/** Initial "nothing published yet" sentinel; any real percent (>= 0) is at
 *  least this far above it, guaranteeing the first progress report goes out. */
#define OTA_PROGRESS_NEVER (-100)
/** Idle/unknown marker for s_ota_progress_pct (no percent in flight). */
#define OTA_PROGRESS_IDLE (-1)

static volatile int s_ota_progress_pct = OTA_PROGRESS_IDLE;
static int s_ota_last_published_pct = OTA_PROGRESS_NEVER;
static bool s_ota_installing;

/** Publish OTA status to HA: current version sensor plus a progress sensor
 *  while an install is running. */
static void mqtt_publish_ota_state(void) {
    if (s_mqtt == NULL) {
        return;
    }
    /* Version strings are capped at BEDREST_VERSION_STR_MAX_LEN (32 incl.
     * NUL) by the OTA component; 16 bytes of slack keeps this
     * truncation-proof even if that cap ever grows. */
    char buf[BEDREST_VERSION_STR_MAX_LEN + 16];
    snprintf(buf, sizeof(buf), "%s", bedrest_ota_current_version());
    mqtt_publish_retained(s_topic_state_firmware_ver, buf);

    if (s_ota_progress_pct >= 0) {
        snprintf(buf, sizeof(buf), "%d", s_ota_progress_pct);
        mqtt_publish_retained(s_topic_state_ota_progress, buf);
    }
}

/** Progress callback for bedrest_ota_install: republish the percent sensor
 *  at most every OTA_PROGRESS_PUBLISH_STEP% so a 1MB+ download doesn't flood
 *  the broker. */
static void ota_progress_cb(size_t written, size_t total, void *ctx) {
    (void)ctx;
    if (total == 0) {
        return;
    }
    int pct = (int)((written * 100) / total);
    if (pct - s_ota_last_published_pct >= OTA_PROGRESS_PUBLISH_STEP ||
        pct == 100 /* always publish the final value */) {
        s_ota_last_published_pct = pct;
        s_ota_progress_pct = pct;
        /* Sized for any int decimal form; the value itself is clamped to
         * 0-100 by construction above. */
        char buf[sizeof("-2147483648")];
        snprintf(buf, sizeof(buf), "%d", pct);
        mqtt_publish_retained(s_topic_state_ota_progress, buf);
    }
}

/** Install task body: download + validate the new image, then reboot.
 *  Runs on its own task so the MQTT event loop stays responsive. */
static void ota_install_task(void *arg) {
    s_ota_installing = true;
    s_ota_progress_pct = 0;
    s_ota_last_published_pct = OTA_PROGRESS_NEVER;
    mqtt_publish_cmd_response("install_update", true, NULL);

    esp_err_t err = bedrest_ota_install(ota_progress_cb, NULL);
    if (err != ESP_OK) {
        s_ota_installing = false;
        s_ota_progress_pct = OTA_PROGRESS_IDLE;
        mqtt_publish_cmd_response("install_update", false,
                                  esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    mqtt_publish_cmd_response("install_update", true, "rebooting");
    vTaskDelay(pdMS_TO_TICKS(1000)); /* let the ack publish */
    esp_restart();
}

/** Handle an MQTT ota command: check_update or install_update. */
static void handle_ota_command(const char *cmd_name) {
    if (!bedrest_ota_enabled()) {
        mqtt_publish_cmd_response(cmd_name, false,
                                  "no OTA base URL configured");
        return;
    }
    if (strcmp(cmd_name, "check_update") == 0) {
        char latest[BEDREST_VERSION_STR_MAX_LEN] = {0};
        bedrest_ota_check_result_t r = bedrest_ota_check(latest, sizeof(latest));
        mqtt_publish_retained(s_topic_state_latest_ver,
                              r == BEDREST_OTA_UPDATE_ERROR ? "error" : latest);
        if (r == BEDREST_OTA_UPDATE_AVAILABLE) {
            mqtt_publish_cmd_response(cmd_name, true, "update available");
        } else if (r == BEDREST_OTA_UPDATE_NONE) {
            mqtt_publish_cmd_response(cmd_name, true, "up to date");
        } else {
            mqtt_publish_cmd_response(cmd_name, false, "check failed");
        }
        return;
    }
    if (strcmp(cmd_name, "install_update") == 0) {
        if (s_ota_installing) {
            mqtt_publish_cmd_response(cmd_name, false,
                                      "install already in progress");
            return;
        }
        /* Install runs on its own task; it reboots on success. */
        BaseType_t ok = xTaskCreate(ota_install_task, "ota_inst", 8192, NULL, 6,
                                    NULL);
        if (ok != pdPASS) {
            mqtt_publish_cmd_response(cmd_name, false, "task create failed");
        }
        return;
    }
    mqtt_publish_cmd_response(cmd_name, false, "unknown ota command");
}

/** Send a fixed or parameterized bed command packet over BLE. */
static esp_err_t bedrest_send_command(const char *cmd_name, bool has_value,
                                      uint32_t value) {
    uint8_t packet[BEDREST_CMD_MAX_LEN];
    size_t len = 0;
    if (has_value) {
        len = bedrest_encode_arg(cmd_name, value, packet, sizeof(packet));
    } else {
        len = bedrest_encode_fixed(cmd_name, packet, sizeof(packet));
    }
    if (len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return bedrest_ble_send(packet, len);
}

/** Send one fixed bed command over BLE; used by the motion watchdog to
 *  force-stop latched motion (see motion_control_start). */
static esp_err_t motion_send_stop_cmd(const char *cmd_name) {
    return bedrest_send_command(cmd_name, false, 0);
}

/** Watchdog force-stop notifier: report on the command response topic so
 *  HA/logs see why motion was cut (mirrors the pre-refactor behavior). */
static void motion_watchdog_stopped(const char *reason) {
    mqtt_publish_cmd_response("watchdog", false, reason);
}

/**
 * Handle one command message. JSON schema:
 *   {"cmd":"flat"}                          fixed command
 *   {"cmd":"headposition","value":50}      decimal parameterized command
 *   {"cmd":"headup","timeout_ms":3000}     momentary motion with auto-stop
 */
static void handle_command_json(const char *json) {
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        mqtt_publish_cmd_response("?", false, "invalid json");
        return;
    }

    /* Sized from the widest timeout bounds text; lives for the whole handler
     * so `err` can point into it safely. */
    char err_buf[sizeof("timeout_ms out of range (") + 10 + 1 + 10 + 2];

    const char *err = NULL;
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(cmd) || cmd->valuestring[0] == '\0') {
        err = "missing 'cmd'";
    }

    if (err == NULL) {
        const char *cmd_name = cmd->valuestring;

        /* Optional decimal parameter. */
        bool has_value = false;
        uint32_t value = 0;
        cJSON *val = cJSON_GetObjectItemCaseSensitive(root, "value");
        if (val != NULL) {
            if (cJSON_IsNumber(val)) {
                double d = val->valuedouble;
                if (d < 0 || d > 0xFFFFFFFFu || d != (double)(uint32_t)d) {
                    err = "value out of range";
                } else {
                    value = (uint32_t)d;
                    has_value = true;
                }
            } else if (cJSON_IsString(val)) {
                /* Accept numeric strings (HA templates sometimes emit these),
                 * decimal only — hex is intentionally not supported. */
                char *end = NULL;
                unsigned long v = strtoul(val->valuestring, &end, 10);
                if (end == val->valuestring || *end != '\0' || v > 0xFFFFFFFFu) {
                    err = "value must be a decimal integer";
                } else {
                    value = (uint32_t)v;
                    has_value = true;
                }
            } else {
                err = "value must be a number";
            }
        }

        /* Optional motion timeout for hold-to-move commands. */
        unsigned timeout_ms = 0;
        cJSON *to = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
        if (to != NULL && cJSON_IsNumber(to) &&
            to->valuedouble >= MOTION_TIMEOUT_MIN_MS &&
            to->valuedouble <= MOTION_TIMEOUT_MAX_MS) {
            timeout_ms = (unsigned)to->valuedouble;
        } else if (to != NULL) {
            bedrest_fmt_or_fail(err_buf, sizeof(err_buf),
                                "timeout_ms out of range (%u-%u)",
                                (unsigned)MOTION_TIMEOUT_MIN_MS,
                                (unsigned)MOTION_TIMEOUT_MAX_MS);
            err = err_buf;
        }

        /* Stop commands only clear latches; they are always valid and never
         * need a value. Handled here so the whole command surface lives in
         * one place. */
        if (err == NULL &&
            (strcmp(cmd_name, "stopmotion") == 0 ||
             strcmp(cmd_name, "stopmassagemotion") == 0 ||
             strcmp(cmd_name, "stopmassage") == 0)) {
            motion_handle(cmd_name, 0);
            mqtt_publish_cmd_response(cmd_name, true, NULL);
            cJSON_Delete(root);
            return;
        }

        /* OTA commands: check/install firmware from the configured release
         * feed. Dispatched before bed-command lookup so they never collide
         * with the bed protocol surface. */
        if (err == NULL &&
            (strcmp(cmd_name, "check_update") == 0 ||
             strcmp(cmd_name, "install_update") == 0)) {
            handle_ota_command(cmd_name);
            cJSON_Delete(root);
            return;
        }

        bool is_motion = err == NULL && motion_is_motion_command(cmd_name);
        if (err == NULL) {
            /* Reject commands that need a value if none was given, and vice
             * versa, so typos fail loudly instead of silently no-oping.
             * Motion commands are not parameterized, so they fall in the
             * "does not take 'value'" case like any other fixed command. */
            size_t argc = bedrest_arg_cmd_count();
            bool wants_value = false;
            for (size_t i = 0; i < argc; i++) {
                if (strcmp(bedrest_arg_cmd_at(i)->name, cmd_name) == 0) {
                    wants_value = true;
                    break;
                }
            }
            if (wants_value && !has_value) {
                err = "command requires 'value'";
            } else if (!wants_value && has_value) {
                err = "command does not take 'value'";
            }
        }

        if (err == NULL) {
            esp_err_t send_err = bedrest_send_command(cmd_name, has_value, value);
            if (send_err == ESP_ERR_INVALID_ARG) {
                err = "unknown command or value out of range";
            } else if (send_err != ESP_OK) {
                err = esp_err_to_name(send_err); /* e.g. bed not connected */
            }
        }

        if (err == NULL && is_motion) {
            /* Latch motion: record it and arm the watchdog (motion_control).
             * A later stopmotion/stopmassagemotion clears the latch. The
             * packet itself was already sent above. */
            motion_handle(cmd_name, timeout_ms);
        }

        if (err != NULL) {
            ESP_LOGW(TAG, "Command rejected: %s (%s)",
                     cJSON_IsString(cmd) ? cmd->valuestring : "?", err);
            mqtt_publish_cmd_response(cJSON_IsString(cmd) ? cmd->valuestring : "?",
                                      false, err);
        } else {
            mqtt_publish_cmd_response(cmd_name, true, NULL);
        }
    } else {
        mqtt_publish_cmd_response("?", false, err);
    }

    cJSON_Delete(root);
}

/** Publish one retained state topic with a bare numeric payload. Sized from
 *  the widest uint32_t decimal form (UINT32_MAX = "4294967295") + NUL. */
static void publish_state(const char *topic, uint32_t value) {
    char buf[sizeof("4294967295")];
    snprintf(buf, sizeof(buf), "%" PRIu32, value);
    mqtt_publish_retained(topic, buf);
}

/** BLE status callback: fan out to per-attribute state topics + JSON blob. */
static void on_bed_status(const bedrest_status_t *st, void *ctx) {
    if (s_mqtt == NULL) {
        return;
    }

    /* Individual retained topics for HA number entities. */
    publish_state(s_topic_state_head_pos, st->head_pos);
    publish_state(s_topic_state_foot_pos, st->foot_pos);
    publish_state(s_topic_state_head_massage, st->head_massage);
    publish_state(s_topic_state_foot_massage, st->foot_massage);

    /* Combined JSON snapshot for debugging / non-HA consumers. Sized from
     * the format's fixed text plus 4 x UINT32_MAX digits (worst case). */
    char buf[sizeof("{\"head_pos\":,\"foot_pos\":,\"head_massage\":,"
                 "\"foot_massage\":}") + 4 * 10];
    snprintf(buf, sizeof(buf),
             "{\"head_pos\":%u,\"foot_pos\":%u,"
             "\"head_massage\":%u,\"foot_massage\":%u}",
             st->head_pos, st->foot_pos, st->head_massage, st->foot_massage);
    mqtt_publish_retained(s_topic_status, buf);

    /* Position-limit auto-stop: while a direction-specific motion command is
     * latched, reaching the end of travel in that direction means the bed
     * can't move further — stop instead of stalling the motor. */
    if (motion_position_limit_reached(st->head_pos, st->foot_pos)) {
        ESP_LOGI(TAG, "Position limit reached during motion; stopping");
        motion_force_stop("position limit reached", true);
        mqtt_publish_cmd_response("watchdog", false, "position limit reached");
    }
}

/** BLE link callback: availability reflects bed connectivity. */
static void on_bed_link(bool connected, void *ctx) {
    mqtt_publish_availability(connected);
}

/** Publish retained Home Assistant discovery configs for every entity. */
static void mqtt_publish_ha_discovery(void) {
    if (s_mqtt == NULL) {
        return; /* called from the event task; be defensive */
    }
    char cfg[HA_DISCOVERY_MAX_LEN];
    /* homeassistant/<component>/bedrest_<label>_<object_id>/config; the
     * longest component/object ids are literals below, so size from the
     * label limit plus their combined worst-case length. */
    char topic[sizeof("homeassistant//bedrest__/_/config") +
               sizeof("binary_sensor") + sizeof("stopmassagemotion") - 2 +
               TOPIC_LABEL_LEN];

    /* All entities share one HA device per bed. Label is validated to
     * [A-Za-z0-9_-] with BEDREST_LABEL_MAX_LEN at config load, so these
     * cannot truncate; the fmt_or_fail check guards against future changes. */
    char device_id[sizeof("bedrest_") + TOPIC_LABEL_LEN];
    char device_name[TOPIC_LABEL_LEN + sizeof(" Bed")];
    if (!fmt_or_fail(device_id, sizeof(device_id), "bedrest_%s", s_cfg.label) ||
        !fmt_or_fail(device_name, sizeof(device_name), "%s Bed", s_cfg.label)) {
        return;
    }

    ha_discovery_entity_t e = {0};
    e.base_topic = s_topic_base;
    e.device_id = device_id;
    e.device_name = device_name;

/* Macro params are prefixed to avoid colliding with the struct member
 * names (e.component / e.object_id / e.name) in the macro body. */
#define HA_PUBLISH(cmp_, obj_, nm_)                                   \
    do {                                                                \
        e.component = (cmp_);                                         \
        e.object_id = (obj_);                                         \
        e.name = (nm_);                                               \
        size_t n = ha_discovery_config(cfg, sizeof(cfg), &e);         \
        if (n == 0) {                                                 \
            ESP_LOGE(TAG, "Discovery config failed: %s", obj_);       \
        } else if (!fmt_or_fail(topic, sizeof(topic),                 \
                                "homeassistant/%s/bedrest_%s_%s/config", \
                                cmp_, s_cfg.label, obj_)) {          \
            /* truncation avoided; skip this entity */               \
        } else {                                                      \
            esp_mqtt_client_publish(s_mqtt, topic, cfg, n, 0, 1);     \
        }                                                             \
    } while (0)

    /* Availability sensor: gates every other entity's usability. */
    e.attr = NULL;
    HA_PUBLISH("binary_sensor", "availability", "Bed Connectivity");

    /* Number entities: positions and massage levels (sliders). Ranges match
     * the wire protocol limits enforced by bedrest_encode_arg() (see
     * ARG_COMMANDS): position 0-100, massage level 0-10. */
    e.attr = "head_pos";
    e.min_val = 0;
    e.max_val = BED_POSITION_MAX;
    HA_PUBLISH("number", "head_position", "Head Position");
    e.attr = "foot_pos";
    HA_PUBLISH("number", "foot_position", "Foot Position");
    e.attr = "head_massage";
    e.max_val = BED_MASSAGE_MAX;
    HA_PUBLISH("number", "head_massage", "Head Massage");
    e.attr = "foot_massage";
    HA_PUBLISH("number", "foot_massage", "Foot Massage");

    /* One-shot buttons (names humanized for the dashboard). */
    static const struct { const char *id; const char *name; } one_shots[] = {
        {"flat", "Flat"}, {"zerog", "Zero-G"}, {"antisnore", "Anti Snore"},
        {"stoptimer", "Stop Timer"}, {"lighttoggle", "Light Toggle"},
        {"memsave1", "Save Preset 1"}, {"memsave2", "Save Preset 2"},
        {"memsave3", "Save Preset 3"}, {"memsave4", "Save Preset 4"},
        {"memrecall1", "Recall Preset 1"}, {"memrecall2", "Recall Preset 2"},
        {"memrecall3", "Recall Preset 3"}, {"memrecall4", "Recall Preset 4"},
    };
    e.attr = NULL;
    e.min_val = 0;
    e.max_val = 0;
    e.timeout_ms = 0;
    for (size_t i = 0; i < sizeof(one_shots) / sizeof(one_shots[0]); i++) {
        HA_PUBLISH("button", one_shots[i].id, one_shots[i].name);
    }

    /* Motion buttons: latched until the matching stop command. The watchdog
     * guarantees they never run away if a release is lost. For press-and-hold
     * dashboards, wire mousedown/mouseup to these plus stopmotion via a
     * custom card (see README). */
    static const struct { const char *id; const char *name; } motions[] = {
        {"headup", "Head Up"}, {"headdown", "Head Down"},
        {"footup", "Foot Up"}, {"footdown", "Foot Down"},
        {"massageheadup", "Massage Head Up"},
        {"massageheaddown", "Massage Head Down"},
        {"massagefootup", "Massage Foot Up"},
        {"massagefootdown", "Massage Foot Down"},
    };
    for (size_t i = 0; i < sizeof(motions) / sizeof(motions[0]); i++) {
        HA_PUBLISH("button", motions[i].id, motions[i].name);
    }
    HA_PUBLISH("button", "stopmotion", "Stop Motion");
    HA_PUBLISH("button", "stopmassagemotion", "Stop Massage Motion");
    HA_PUBLISH("button", "stopmassage", "Stop Massage");

    /* Full-body massage preset select: options are the wire values 0x41-0x44
     * sent back as decimal. Fire-and-forget (bed reports no active preset). */
    e.options_json = "[\"65\",\"66\",\"67\",\"68\"]";
    HA_PUBLISH("select", "fullbodymassage", "Full Body Massage");

    /* OTA status text sensors: current firmware version, latest release seen
     * by the last check_update, and install progress percent. Buttons below
     * trigger check/install; publishing is retained so HA re-reads on boot. */
    e.attr = "firmware_version";
    HA_PUBLISH("text_sensor", "firmware_version", "Firmware Version");
    e.attr = "latest_version";
    HA_PUBLISH("text_sensor", "latest_version", "Latest Firmware");
    e.attr = "ota_progress";
    HA_PUBLISH("text_sensor", "ota_progress", "OTA Progress");

    /* OTA command buttons. */
    HA_PUBLISH("button", "check_update", "Check for Update");
    HA_PUBLISH("button", "install_update", "Install Update");

#undef HA_PUBLISH
    ESP_LOGI(TAG, "Published Home Assistant discovery configs");
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t ev = event_data;
    switch (event_id) {
    case MQTT_EVENT_CONNECTED: {
        ESP_LOGI(TAG, "MQTT connected");
        s_mqtt = ev->client;

        esp_mqtt_client_subscribe(s_mqtt, s_topic_cmd, 0);

        /* Announce ourselves and register with Home Assistant. Retained
         * state topics survive broker restarts, so HA recovers entity state
         * on its own; we only need to re-announce availability + discovery.
         * Availability reflects the BLE link, not just the MQTT link: if the
         * bed is unreachable we must not claim online. */
        mqtt_publish_availability(bedrest_ble_connected());
        mqtt_publish_ha_discovery();
        /* Announce current firmware so the version sensor has a value even
         * before any check_update runs. */
        mqtt_publish_ota_state();
        break;
    }
    case MQTT_EVENT_DATA: {
        /* Command payloads are tiny (< 64 bytes in practice). Anything
         * larger is rejected rather than silently truncated, so a split or
         * oversized message fails loudly instead of parsing as "invalid
         * json". esp-mqtt delivers longer messages in multiple events; we
         * deliberately don't reassemble (no legitimate command needs it). */
        if (ev->total_data_len <= 0 || ev->total_data_len >= CMD_MAX_LEN) {
            ESP_LOGW(TAG, "Rejecting MQTT command of %d bytes", ev->total_data_len);
            mqtt_publish_cmd_response("?", false, "payload too large");
            break;
        }
        if (ev->current_data_offset != 0 || ev->data_len < ev->total_data_len) {
            /* Fragmented delivery: we don't reassemble (no legitimate command
             * needs it), so the message simply never parses. Log once per
             * stray chunk and move on. */
            ESP_LOGW(TAG, "Ignoring fragmented MQTT command (%d of %d bytes)",
                     ev->data_len, ev->total_data_len);
            break;
        }
        char data[CMD_MAX_LEN];
        memcpy(data, ev->data, ev->data_len);
        data[ev->data_len] = '\0';
        handle_command_json(data);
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

    /* Stable client id + last will so the broker (and Home Assistant's
     * availability tracking) can tell when this device dies ungracefully.
     * esp_mqtt_client_init copies the client id, so a stack buffer is fine. */
    static char s_client_id[sizeof("bedrest-") + TOPIC_LABEL_LEN];
    if (!fmt_or_fail(s_client_id, sizeof(s_client_id), "bedrest-%s",
                     s_cfg.label)) {
        return; /* label unexpectedly too long; refuse to start MQTT */
    }
    cfg.credentials.client_id = s_client_id;
    /* Availability payload: keep msg and msg_len derived from one literal so
     * they can't drift apart (a wrong length silently truncates the will). */
    static const char s_will_msg[] = "offline";
    cfg.session.last_will.topic = s_topic_avail;
    cfg.session.last_will.msg = s_will_msg;
    cfg.session.last_will.msg_len = sizeof(s_will_msg) - 1;
    cfg.session.last_will.qos = 0;
    cfg.session.last_will.retain = 1;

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

    if (!mqtt_topics_init()) {
        ESP_LOGE(TAG, "Topic construction failed; not starting MQTT");
        return;
    }
    mqtt_start();
    motion_control_start(motion_send_stop_cmd, motion_watchdog_stopped);

    uint8_t mac[BEDREST_MAC_BYTES];
    if (!bedrest_config_mac_bytes(&s_cfg, mac)) {
        ESP_LOGE(TAG, "Invalid bed MAC: '%s'", s_cfg.bed_mac);
        return;
    }

    ESP_ERROR_CHECK(bedrest_ble_start(mac, s_cfg.label, on_bed_status, NULL,
                                      on_bed_link));

    ESP_LOGI(TAG, "BedREST %s (%s) up for bed '%s'",
             BEDREST_FIRMWARE_VERSION, BEDREST_GIT_COMMIT, s_cfg.label);
}
