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

typedef struct {
    char ssid[33];       /* WiFi SSID */
    char pass[65];       /* WiFi password */
    char mqtt_uri[128];  /* e.g. mqtt://host:1883 */
    char mqtt_user[64];  /* may be empty for anonymous */
    char mqtt_pass[64];  /* may be empty */
    char bed_mac[18];    /* "AA:BB:CC:DD:EE:FF" */
    char label[32];      /* bed label used in MQTT topics */
    char ota_url_base[160]; /* Gitea release base URL, e.g.
                               https://git.example/api/v1/repos/OWNER/REPO/
                               releases/download; empty disables OTA checks */
    char ota_token[64];  /* optional read-only token for private repos */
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

/** Parse cfg->bed_mac into 6 bytes; returns true on success. */
bool bedrest_config_mac_bytes(const bedrest_config_t *cfg, uint8_t mac[6]);

/** True if `s` is a valid bed label: 1-31 chars of [A-Za-z0-9_-]. Labels
 *  flow into MQTT topics, the client id and HA device ids, so anything else
 *  risks topic/wildcard injection. */
bool bedrest_config_label_valid(const char *s);
