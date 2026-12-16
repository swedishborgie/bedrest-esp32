/**
 * Home Assistant discovery announcements: publishes retained config messages
 * for every entity on MQTT connect. Split out of mqtt_service.c; the payload
 * rendering itself lives in ha_discovery.c (host-testable). See mqtt_int.h
 * for the shared interface.
 */
#include "mqtt_int.h"

#include <stddef.h>
#include <stdio.h>

#include "esp_log.h"
#include "mqtt_client.h"

#include "ha_discovery.h"
#include "util.h"

static const char *TAG = "mqtt_svc";

/* Topic buffers owned by mqtt_service.c; sized from BEDREST_LABEL_MAX_LEN. */
#define TOPIC_LABEL_LEN (BEDREST_LABEL_MAX_LEN + 1)

/** Publish retained HA discovery configs for every entity. */
void mqtt_ha_discovery_publish(const char *label, const char *base_topic) {
    if (!mqtt_service_is_connected()) {
        return; /* called from the event task; be defensive */
    }
    char cfg[HA_DISCOVERY_MAX_LEN];
    /* homeassistant/<component>/bedrest_<label>_<object_id>/config; the
     * longest component/object ids are literals below, so size from the
     * label limit plus their combined worst-case length. */
    char topic[sizeof("homeassistant//bedrest__/_/config") +
               sizeof("binary_sensor") + sizeof("firmware_version") - 1 +
               TOPIC_LABEL_LEN];

    /* All entities share one HA device per bed. Label is validated to
     * [A-Za-z0-9_-] with BEDREST_LABEL_MAX_LEN at config load, so these
     * cannot truncate; the fmt_or_fail check guards against future changes. */
    char device_id[sizeof("bedrest_") + TOPIC_LABEL_LEN];
    char device_name[TOPIC_LABEL_LEN + sizeof(" Bed")];
    if (!mqtt_fmt_or_fail(device_id, sizeof(device_id), "bedrest_%s", label) ||
        !mqtt_fmt_or_fail(device_name, sizeof(device_name), "%s Bed", label)) {
        return;
    }

    ha_discovery_entity_t e = {0};
    e.base_topic = base_topic;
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
        } else if (!mqtt_fmt_or_fail(topic, sizeof(topic),           \
                                "homeassistant/%s/bedrest_%s_%s/config", \
                                cmp_, label, obj_)) {                 \
            /* truncation avoided; skip this entity */               \
        } else {                                                      \
            esp_mqtt_client_publish(mqtt_service_get_client(), topic, \
                                    cfg, n, 0, 1);                    \
        }                                                             \
    } while (0)

    /* Availability sensor: gates every other entity's usability. */
    e.attr = NULL;
    e.cmd_name = NULL;
    HA_PUBLISH("binary_sensor", "availability", "Bed Connectivity");

    /* Number entities: positions and massage levels (sliders). Ranges match
     * the wire protocol limits enforced by bedrest_encode_arg() (see
     * ARG_COMMANDS): position 0-100, massage level 0-10. The object id is
     * snake_case for HA but the encoder wants its own names, so cmd_name
     * maps them explicitly. */
    e.attr = "head_pos";
    e.cmd_name = "headposition";
    e.min_val = BED_POSITION_MIN;
    e.max_val = BED_POSITION_MAX;
    HA_PUBLISH("number", "head_position", "Head Position");
    e.attr = "foot_pos";
    e.cmd_name = "footposition";
    HA_PUBLISH("number", "foot_position", "Foot Position");
    e.attr = "head_massage";
    e.cmd_name = "headmassage";
    e.min_val = BED_MASSAGE_MIN;
    e.max_val = BED_MASSAGE_MAX;
    HA_PUBLISH("number", "head_massage", "Head Massage");
    e.attr = "foot_massage";
    e.cmd_name = "footmassage";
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
    e.cmd_name = NULL;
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
    /* stopmotion halts head/foot position movement; stopmassage clears both
     * position and massage latches and also cancels a running full-body
     * program. */
    HA_PUBLISH("button", "stopmotion", "Stop Position Motion");
    HA_PUBLISH("button", "stopmassage", "Stop Massage");

    /* Full-body massage select: programs 1-4 (0x41-0x44, wire bytes 55 41 14
     * .. 55 44 11). The bed reports no active program and has no cancel
     * frame; stopping is done with the Stop Massage button (stopmassage),
     * which zeroes both wave massage sliders. cmd_name == object_id here; set
     * explicitly for symmetry. */
    e.options_json = "[\"65\",\"66\",\"67\",\"68\"]";
    e.cmd_name = "fullbodymassage";
    HA_PUBLISH("select", "fullbodymassage", "Full Body Massage Program");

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
