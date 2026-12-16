/**
 * MQTT OTA support: status sensors, install task, command routing. See
 * mqtt_int.h for the shared interface with the rest of the MQTT service
 * modules.
 */
#include "mqtt_int.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_system.h"

#include "mqtt_service.h"
#include "ota_update.h"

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
void mqtt_ota_publish_state(void) {
    if (!mqtt_service_is_connected()) {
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
void mqtt_ota_handle_command(const char *cmd_name) {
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
