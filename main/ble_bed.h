/**
 * BLE bed driver for Reverie MotionSIGNATURE beds over NimBLE.
 *
 * Connects to a single bed (identified by MAC), discovers the BedREST
 * service/characteristic, subscribes for notifications and forwards parsed
 * status updates via a callback. Reconnects automatically when disconnected.
 */
#pragma once

#include "esp_err.h"
#include "bedrest_config.h" /* BEDREST_MAC_BYTES */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Parsed bed status, mirrors the 0x55 0x00 notification payload. */
typedef struct {
    uint8_t head_pos;     /**< Head position 0-100. */
    uint8_t foot_pos;     /**< Foot position 0-100. */
    uint8_t head_massage; /**< Head massage level 0-10. */
    uint8_t foot_massage; /**< Foot massage level 0-10. */
} bedrest_status_t;

/** Callback invoked from the NimBLE host task when a status frame arrives. */
typedef void (*bedrest_status_cb_t)(const bedrest_status_t *status, void *user_ctx);

/** Callback invoked from the NimBLE host task when the GATT link to the bed
 *  goes up or down. Used to drive MQTT availability reporting. */
typedef void (*bedrest_link_cb_t)(bool connected, void *user_ctx);

/** Initialize the BLE stack and start scanning for the configured bed.
 *  `bed_mac` must point to BEDREST_MAC_BYTES (6) bytes (see bedrest_config.h) */
esp_err_t bedrest_ble_start(const uint8_t bed_mac[BEDREST_MAC_BYTES], const char *label,
                            bedrest_status_cb_t on_status, void *user_ctx,
                            bedrest_link_cb_t on_link);

/** Send an already-encoded command packet to the bed (write without response). */
esp_err_t bedrest_ble_send(const uint8_t *packet, size_t len);

/** True if we currently have a GATT connection to the bed. */
bool bedrest_ble_connected(void);

#ifdef __cplusplus
}
#endif