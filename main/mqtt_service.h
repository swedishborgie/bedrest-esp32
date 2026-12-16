/**
 * MQTT service: topics, client lifecycle and state publication for BedREST.
 *
 * Owns the esp-mqtt client handle, all `bedrest/<label>/...` topic buffers,
 * retained-state publishing helpers and the motion watchdog wiring. Command
 * dispatch lives in mqtt_commands.c, OTA command handling in mqtt_ota.c and
 * the HA discovery announcement in ha_discovery_publish.c (all sharing state
 * through the private mqtt_int.h).
 *
 * main.c keeps only boot orchestration (config load, WiFi STA retry/portal
 * fallback, BLE start) plus the BLE callbacks, which forward here.
 */
#pragma once

#include <stdbool.h>
#include "mqtt_client.h"
#include "ble_bed.h"

/** Initialize topic buffers from `label` and connect to the broker configured
 *  in `mqtt_uri`/`mqtt_user`/`mqtt_pass`. Also starts the motion watchdog.
 *  Returns false if topic construction or client init failed (caller must not
 *  start BLE-dependent publishing). */
bool mqtt_service_start(const char *label, const char *mqtt_uri,
                        const char *mqtt_user, const char *mqtt_pass);

/** Install a callback receiving the esp-mqtt client handle right after init.
 *  main uses this to tear the client down when a config change requires an
 *  MQTT restart (see on_config_saved in main.c). */
void mqtt_service_set_client_cb(void (*cb)(esp_mqtt_client_handle_t));

/** Publish the bed's reported positions/massage levels: per-attribute
 *  retained topics plus the combined JSON status blob, then run the motion
 *  position-limit auto-stop (see motion_control). Use as the ble_bed status
 *  callback. */
void mqtt_publish_bed_status(const bedrest_status_t *st);

/** Publish online/offline on the availability topic (retained). Used by the
 *  BLE link callback and on MQTT connect. */
void mqtt_publish_availability(bool online);

/** Publish a command ack/error on cmd/response, serialized with cJSON so
 *  attacker-controlled strings can't break out of the JSON. Returns false if
 *  the response could not be published (e.e. MQTT not connected). */
bool mqtt_publish_cmd_response(const char *cmd, bool ok, const char *error);