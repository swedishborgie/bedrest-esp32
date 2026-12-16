/**
 * Private interface between the MQTT service modules.
 *
 * mqtt_service.c owns the esp-mqtt client and all topic buffers; the split
 * modules (mqtt_commands.c, mqtt_ota.c, ha_discovery_publish.c) reach the
 * shared bits through this header only. Nothing outside the main component
 * should include it — the public surface stays in mqtt_service.h.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "mqtt_client.h"

/* Largest command payload we accept; oversized or fragmented messages are
 * rejected rather than reassembled (see MQTT_EVENT_DATA in mqtt_service.c). */
#define CMD_MAX_LEN 192

#include "bedrest_protocol.h" /* BED_POSITION_MIN/MAX, BED_MASSAGE_MIN/MAX */
#include "bedrest_config.h"     /* BEDREST_LABEL_MAX_LEN */

/* The esp-mqtt client handle (NULL when disconnected). */
extern esp_mqtt_client_handle_t mqtt_service_get_client(void);

/* Topic buffers owned by mqtt_service.c. */
extern char s_topic_base[]; /* bedrest/<label> */
extern char s_topic_cmd[];
extern char s_topic_resp[];
extern char s_topic_state_firmware_ver[];
extern char s_topic_state_latest_ver[];
extern char s_topic_state_ota_progress[];

/** Format into buf, failing loudly (logs + returns false) on truncation. */
bool mqtt_fmt_or_fail(char *buf, size_t size, const char *fmt, ...);

/** True while the MQTT client is connected (publishes are no-ops otherwise). */
bool mqtt_service_is_connected(void);

/** Publish to an arbitrary topic, retained, QoS 0. No-op if not connected. */
void mqtt_publish_retained(const char *topic, const char *payload);

/** Parse and dispatch one command payload (mqtt_commands.c). Buffer must be
 *  CMD_MAX_LEN bytes; may be rewritten in place (bare-name wrapping). */
void mqtt_dispatch_command(char *json);

/** Send one fixed bed command over BLE (no value); used by the motion
 *  watchdog to force-stop latched motion. */
esp_err_t mqtt_commands_send_stop_cmd(const char *cmd_name);

/** Watchdog force-stop notifier: reports on the command response topic. */
void mqtt_commands_watchdog_stopped(const char *reason);

/** Handle an OTA MQTT command: check_update or install_update
 *  (mqtt_ota.c). Rejects with a cmd/response error when OTA is disabled. */
void mqtt_ota_handle_command(const char *cmd_name);

/** Publish the current firmware version + install progress sensors
 *  (retained; called on MQTT connect and while an install runs). */
void mqtt_ota_publish_state(void);

/** Publish retained Home Assistant discovery configs for every entity
 *  (ha_discovery_publish.c). No-op if MQTT is not connected. */
void mqtt_ha_discovery_publish(const char *label, const char *base_topic);
