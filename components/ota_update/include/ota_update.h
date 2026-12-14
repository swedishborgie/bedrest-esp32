/**
 * Private OTA updates for BedREST, pulling release assets from a self-hosted
 * Gitea over HTTPS.
 *
 * Design: the firmware base URL and optional token are fixed in NVS (set via
 * the captive portal); MQTT commands can only trigger a check or an install,
 * never point the device at an arbitrary URL (no SSRF / firmware-injection
 * surface). Version comparison is a pure function so it can be unit-tested on
 * the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "ota_update_version.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Longest version/tag string the OTA layer handles, including NUL. Matches
 * esp_app_desc_t.version in the firmware image header (32 bytes), so any
 * stamped version always fits; callers sizing buffers for versions or release
 * tags should use this instead of a magic number. */
#define BEDREST_VERSION_STR_MAX_LEN 32

/** Outcome of a check_for_update call. */
typedef enum {
    BEDREST_OTA_UPDATE_NONE = 0,   /* already up to date */
    BEDREST_OTA_UPDATE_AVAILABLE,  /* newer release found */
    BEDREST_OTA_UPDATE_ERROR,      /* fetch/parse failed */
} bedrest_ota_check_result_t;

/** Initialize OTA state. Call once after NVS is up. `base_url` and `token`
 *  are copied; empty base_url disables update checks entirely. */
esp_err_t bedrest_ota_init(const char *base_url, const char *token);

/** Current firmware version string (stamped at build time, e.g. "0.1.42"). */
const char *bedrest_ota_current_version(void);

/** Query the Gitea releases API for the latest release tag. On success fills
 *  `latest` (up to out_size bytes) and returns UPDATE_AVAILABLE if it is
 *  newer than the running firmware, UPDATE_NONE otherwise. Never blocks for
 *  longer than the configured HTTP timeout. */
bedrest_ota_check_result_t bedrest_ota_check(char *latest, size_t out_size);

/** Download and install the newest release's firmware asset
 *  (`bedrest-esp32.bin`). Runs on the calling task; publishes progress via
 *  `on_progress` (bytes_written, total_bytes) if non-NULL. On success the
 *  device must reboot (call esp_restart) for the new image to run; this
 *  function does NOT reboot automatically. Returns ESP_OK only when the
 *  image was fully written and validated; the caller then reboots. */
esp_err_t bedrest_ota_install(void (*on_progress)(size_t written, size_t total, void *ctx),
                               void *ctx);

/** True if an OTA base URL is configured. */
bool bedrest_ota_enabled(void);

#ifdef __cplusplus
}
#endif