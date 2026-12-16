/**
 * MQTT service: client lifecycle, topic management and state publication.
 * The other responsibilities that used to live here were extracted into:
 *   - mqtt_commands.c: command JSON parsing + dispatch (incl. OTA routing)
 *   - ha_discovery_publish.c: Home Assistant discovery announcements
 */
#include "mqtt_service.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "bedrest_protocol.h"
#include "ble_bed.h"
#include "bedrest_config.h"
#include "motion_control.h"
#include "mqtt_int.h"

static const char *TAG = "mqtt_svc";

/* ---- client + topics ---- */

static esp_mqtt_client_handle_t s_mqtt;
static char s_label[BEDREST_LABEL_MAX_LEN + 1];

esp_mqtt_client_handle_t mqtt_service_get_client(void) {
    return s_mqtt;
}

bool mqtt_service_is_connected(void) {
    return s_mqtt != NULL;
}


/* Topic buffer sizing: every topic is built from the validated label
 * (<= BEDREST_LABEL_MAX_LEN chars) plus a fixed prefix/suffix, so each buffer
 * is sized as label + literal overhead + slack. The fmt_or_fail checks at
 * build time still guard against future length changes. */
#define TOPIC_LABEL_LEN (BEDREST_LABEL_MAX_LEN + 1)
#define TOPIC_BASE_LEN  (sizeof("bedrest/") - 1 + TOPIC_LABEL_LEN)
#define TOPIC_STATE_LEN (TOPIC_BASE_LEN + sizeof("/state/") - 1 + 16)

char s_topic_base[TOPIC_BASE_LEN]; /* bedrest/<label> */
char s_topic_cmd[TOPIC_BASE_LEN + sizeof("/cmd")];
char s_topic_resp[TOPIC_BASE_LEN + sizeof("/cmd/response")];
static char s_topic_avail[TOPIC_BASE_LEN + sizeof("/availability")];
static char s_topic_status[TOPIC_BASE_LEN + sizeof("/status")];
static char s_topic_state_head_pos[TOPIC_STATE_LEN];
static char s_topic_state_foot_pos[TOPIC_STATE_LEN];
static char s_topic_state_head_massage[TOPIC_STATE_LEN];
static char s_topic_state_foot_massage[TOPIC_STATE_LEN];
/* OTA state topics (HA-facing): current/latest version + install progress;
 * published from mqtt_ota.c. */
char s_topic_state_firmware_ver[TOPIC_STATE_LEN];
char s_topic_state_latest_ver[TOPIC_STATE_LEN];
char s_topic_state_ota_progress[TOPIC_STATE_LEN];

/** Format into buf, failing loudly on truncation. Topic buffers are sized
 *  for the max label (31 chars) + longest suffix; this check exists so a
 *  future label-length change can't silently produce truncated topics.
 *  Shared with mqtt_ota.c / ha_discovery_publish.c via mqtt_service.h. */
bool mqtt_fmt_or_fail(char *buf, size_t size, const char *fmt, ...) {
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
    bool ok = mqtt_fmt_or_fail(s_topic_base, sizeof(s_topic_base), "bedrest/%s",
                          s_label);
    ok &= mqtt_fmt_or_fail(s_topic_cmd, sizeof(s_topic_cmd), "%s/cmd", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_resp, sizeof(s_topic_resp), "%s/cmd/response",
                      s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_avail, sizeof(s_topic_avail), "%s/availability",
                      s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_status, sizeof(s_topic_status), "%s/status",
                      s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_head_pos, sizeof(s_topic_state_head_pos),
                      "%s/state/head_pos", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_foot_pos, sizeof(s_topic_state_foot_pos),
                      "%s/state/foot_pos", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_head_massage,
                      sizeof(s_topic_state_head_massage), "%s/state/head_massage",
                      s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_foot_massage,
                      sizeof(s_topic_state_foot_massage),
                      "%s/state/foot_massage", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_firmware_ver,
                      sizeof(s_topic_state_firmware_ver),
                      "%s/state/firmware_version", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_latest_ver,
                      sizeof(s_topic_state_latest_ver),
                      "%s/state/latest_version", s_topic_base);
    ok &= mqtt_fmt_or_fail(s_topic_state_ota_progress,
                      sizeof(s_topic_state_ota_progress),
                      "%s/state/ota_progress", s_topic_base);
    return ok;
}

void mqtt_publish_retained(const char *topic, const char *payload) {
    if (s_mqtt == NULL) {
        return;
    }
    esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 0, 1);
}

bool mqtt_publish_cmd_response(const char *cmd, bool ok, const char *error) {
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

void mqtt_publish_availability(bool online) {
    mqtt_publish_retained(s_topic_avail, online ? "online" : "offline");
}

/* ---- state publication ---- */

/** Publish one retained state topic with a bare numeric payload. Sized from
 *  the widest uint32_t decimal form (UINT32_MAX = "4294967295") + NUL. */
static void publish_state(const char *topic, uint32_t value) {
    char buf[sizeof("4294967295")];
    snprintf(buf, sizeof(buf), "%" PRIu32, value);
    mqtt_publish_retained(topic, buf);
}

void mqtt_publish_bed_status(const bedrest_status_t *st) {
    if (s_mqtt == NULL || st == NULL) {
        return; /* called from the event task; be defensive */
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

/* ---- client lifecycle ---- */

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
        mqtt_ha_discovery_publish(s_label, s_topic_base);
        /* Announce current firmware so the version sensor has a value even
         * before any check_update runs. */
        mqtt_ota_publish_state();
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
        mqtt_dispatch_command(data);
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

static void (*s_client_cb)(esp_mqtt_client_handle_t);

void mqtt_service_set_client_cb(void (*cb)(esp_mqtt_client_handle_t)) {
    s_client_cb = cb;
}

bool mqtt_service_start(const char *label, const char *mqtt_uri,
                        const char *mqtt_user, const char *mqtt_pass) {
    if (label == NULL || mqtt_uri == NULL ||
        strlen(label) > BEDREST_LABEL_MAX_LEN) {
        return false;
    }
    strlcpy(s_label, label, sizeof(s_label));
    if (!mqtt_topics_init()) {
        ESP_LOGE(TAG, "Topic construction failed; not starting MQTT");
        return false;
    }

    esp_mqtt_client_config_t cfg = {0};
    cfg.broker.address.uri = mqtt_uri;
    /* Broker URI without an explicit port (mqtt://host) is valid: the MQTT
     * client falls back to the transport default port (1883 for tcp, 8883
     * for tls) — see esp_mqtt_client_set_uri()/esp_transport defaults. */
    if (mqtt_user != NULL && strlen(mqtt_user) > 0) {
        cfg.credentials.username = mqtt_user;
        cfg.credentials.authentication.password = mqtt_pass;
    }

    /* Stable client id + last will so the broker (and Home Assistant's
     * availability tracking) can tell when this device dies ungracefully.
     * esp_mqtt_client_init copies the client id, so a stack buffer is fine. */
    static char s_client_id[sizeof("bedrest-") + TOPIC_LABEL_LEN];
    if (!mqtt_fmt_or_fail(s_client_id, sizeof(s_client_id), "bedrest-%s", s_label)) {
        return false; /* label unexpectedly too long; refuse to start MQTT */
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
    if (s_mqtt == NULL) {
        return false;
    }
    if (s_client_cb != NULL) {
        s_client_cb(s_mqtt);
    }
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);

    /* Motion watchdog force-stops latched hold-to-move commands when the
     * release is lost (see motion_control; send/notify callbacks live in
     * mqtt_commands.c). */
    motion_control_start(mqtt_commands_send_stop_cmd,
                         mqtt_commands_watchdog_stopped);
    return true;
}