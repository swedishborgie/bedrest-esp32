/**
 * Persistent device configuration stored in NVS.
 *
 * Values are written by the captive portal (provisioning) and read at boot.
 * Kconfig defaults act as an optional factory fallback for fields not yet
 * saved to NVS, so nothing sensitive has to be compiled into the image.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* MAC address length in bytes. Kept here (component-local) so the component
 * does not depend on main/util.h; main's BLE/portal code reads it from this
 * header via bedrest_config.h. */
#define BEDREST_MAC_BYTES 6

/* Maximum lengths the WiFi driver can actually represent. wifi_sta_config_t
 * stores ssid[32] and password[64], both NUL-terminated, so a 32-char SSID or
 * 64-char password would be silently truncated by strlcpy on the way to
 * esp_wifi_set_config() (wrong AP or confusing failure). Provisioning rejects
 * anything longer; bedrest_config_load() re-checks stored values and fails
 * closed (portal re-provision) rather than using a truncated credential.
 * The buffers below keep one byte of headroom over these limits. */
#define BEDREST_SSID_MAX_LEN 31
#define BEDREST_PASS_MAX_LEN 63

/* Bed label: used in MQTT topics, client id and HA device ids, so it is
 * restricted to [A-Za-z0-9_-] (see bedrest_config_label_valid). */
#define BEDREST_LABEL_MAX_LEN 31

/* MAC address as "AA:BB:CC:DD:EE:FF" plus NUL. */
#define BEDREST_MAC_STR_LEN 18

/* MQTT connection fields. Sized generously (URIs and credentials vary); the
 * portal rejects anything longer rather than storing a truncated value. */
#define BEDREST_MQTT_URI_MAX_LEN 127
#define BEDREST_MQTT_USER_MAX_LEN 63
#define BEDREST_MQTT_PASS_MAX_LEN 63

/* OTA feed settings: base URL of the Gitea repo API root — e.g.
 * https://git.example/api/v1/repos/OWNER/REPO — to which the OTA component
 * appends /releases/latest and /releases/download/<tag>/<asset> (empty
 * disables OTA), plus an optional read-only token for private repos.
 *
 * The ota_update component mirrors these limits as its own buffer sizes
 * (OTA_BASE_URL_MAX / OTA_TOKEN_MAX = value + 1 for NUL); it cannot include
 * this header, so change both places together if these ever move. */
#define BEDREST_OTA_URL_BASE_MAX_LEN 159
#define BEDREST_OTA_TOKEN_MAX_LEN 63

typedef struct {
    char ssid[BEDREST_SSID_MAX_LEN + 2]; /* WiFi SSID (see max-len notes) */
    char pass[BEDREST_PASS_MAX_LEN + 2]; /* WiFi password */
    char mqtt_uri[BEDREST_MQTT_URI_MAX_LEN + 1]; /* e.g. mqtt://host:1883 */
    char mqtt_user[BEDREST_MQTT_USER_MAX_LEN + 1]; /* may be empty */
    char mqtt_pass[BEDREST_MQTT_PASS_MAX_LEN + 1]; /* may be empty */
    char bed_mac[BEDREST_MAC_STR_LEN]; /* "AA:BB:CC:DD:EE:FF" */
    char label[BEDREST_LABEL_MAX_LEN + 1]; /* bed label used in MQTT topics */
    char ota_url_base[BEDREST_OTA_URL_BASE_MAX_LEN + 1];
    char ota_token[BEDREST_OTA_TOKEN_MAX_LEN + 1];
} bedrest_config_t;

/** Initialize NVS (flash init + partition check). Call once at boot. */
esp_err_t bedrest_config_nvs_init(void);

/**
 * Load config from NVS, falling back to Kconfig defaults for missing fields.
 * Returns true only if the result is a complete, valid configuration
 * (SSID non-empty, MQTT URI non-empty, MAC parses as 6 bytes).
 */
bool bedrest_config_load(bedrest_config_t *cfg);

/** Persist all fields to NVS. */
esp_err_t bedrest_config_save(const bedrest_config_t *cfg);

/** Erase all stored config (forces re-provisioning on next boot). */
esp_err_t bedrest_config_erase(void);

/** Parse cfg->bed_mac into BEDREST_MAC_BYTES (6) bytes; returns true on
 *  success and rejects any trailing garbage after the last byte. */
bool bedrest_config_mac_bytes(const bedrest_config_t *cfg,
                              uint8_t mac[BEDREST_MAC_BYTES]);

/** True if `s` is a valid bed label: 1..BEDREST_LABEL_MAX_LEN chars of
 *  [A-Za-z0-9_-]. Labels flow into MQTT topics, the client id and HA device
 *  ids, so anything else risks topic/wildcard injection. */
bool bedrest_config_label_valid(const char *s);
