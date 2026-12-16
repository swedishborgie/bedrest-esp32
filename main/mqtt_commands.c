/**
 * MQTT command parsing and dispatch: JSON validation, bed-command encoding,
 * motion latching and stop-command handling. Split out of mqtt_service.c;
 * see mqtt_int.h for the shared interface.
 */
#include "mqtt_int.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "bedrest_command_parse.h"
#include "bedrest_protocol.h"
#include "ble_bed.h"
#include "motion_control.h"
#include "mqtt_service.h"
#include "util.h" /* bedrest_fmt_or_fail */

static const char *TAG = "mqtt_svc";

/* ---- bed commands ---- */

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
 *  force-stop latched motion (wired in mqtt_service_start). */
esp_err_t mqtt_commands_send_stop_cmd(const char *cmd_name) {
    return bedrest_send_command(cmd_name, false, 0);
}

/** Watchdog force-stop notifier: report on the command response topic so
 *  HA/logs see why motion was cut. */
void mqtt_commands_watchdog_stopped(const char *reason) {
    mqtt_publish_cmd_response("watchdog", false, reason);
}

/* ---- full-body massage cancel ----
 *
 * stopmassage also cancels a timed full-body program (fullbodymassage
 * 0x41-0x44, matching the Reverie app's Service108 massageToLevel(1..4)).
 * The bed exposes NO cancel frame: stopmassage (55 35 60), stopmotion and
 * stoptimer were all verified on hardware NOT to interrupt a running
 * program. The one cancel verified on hardware is zeroing both wave massage
 * sliders (headmassage/footmassage 0), which stops the motors without moving
 * the bed's positions. We always send both on stopmassage: the bed reports
 * no active program, so we cannot know whether a program is running (it may
 * have been started by the physical remote or before a reboot). The extra
 * two frames are harmless when nothing is running.
 *
 * The dispatch code below implements that cancel inline. */

/* ---- command dispatch ---- */

/** Map a structural parse error to the user-facing response text. The
 *  timeout message is formatted into `err_buf` (owned by the caller). */
static const char *parse_err_text(bedrest_parse_err_t err, char *err_buf,
                                  size_t err_buf_size) {
    switch (err) {
    case BEDREST_CMD_PARSE_OK:
        return NULL;
    case BEDREST_CMD_PARSE_INVALID_JSON:
        return "invalid json";
    case BEDREST_CMD_PARSE_MISSING_CMD:
        return "missing 'cmd'";
    case BEDREST_CMD_PARSE_VALUE_RANGE:
        return "value out of range";
    case BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL:
        return "value must be a decimal integer";
    case BEDREST_CMD_PARSE_VALUE_NOT_NUMBER:
        return "value must be a number";
    case BEDREST_CMD_PARSE_TIMEOUT_RANGE:
        bedrest_fmt_or_fail(err_buf, err_buf_size,
                            "timeout_ms out of range (%u-%u)",
                            (unsigned)MOTION_TIMEOUT_MIN_MS,
                            (unsigned)MOTION_TIMEOUT_MAX_MS);
        return err_buf;
    }
    return "invalid command"; /* defensive; enum is exhaustive above */
}

/**
 * Handle one command message. JSON schema:
 *   {"cmd":"flat"}                          fixed command
 *   {"cmd":"headposition","value":50}      decimal parameterized command
 *   {"cmd":"headup","timeout_ms":3000}     momentary motion with auto-stop
 *
 * Also accepts the bare command name as payload (HA entities configured
 * without a payload template send exactly that). The raw payload is logged
 * on rejection so a bad publisher is diagnosable from serial.
 */
void mqtt_dispatch_command(char *json) {
    bedrest_command_req_t req;
    /* Sized from the widest timeout bounds text; lives for the whole handler
     * so `err` can point into it safely. */
    char err_buf[sizeof("timeout_ms out of range (") + 10 + 1 + 10 + 2];

    bedrest_parse_err_t perr = bedrest_parse_command(
        json, CMD_MAX_LEN, MOTION_TIMEOUT_MIN_MS, MOTION_TIMEOUT_MAX_MS, &req);
    if (perr != BEDREST_CMD_PARSE_OK) {
        const char *err = parse_err_text(perr, err_buf, sizeof(err_buf));
        /* Log the payload for a truthful rejection message. */
        ESP_LOGW(TAG, "Rejected command payload: '%s'", json);
        mqtt_publish_cmd_response("?", false, err);
        return;
    }

    {
        const char *cmd_name = req.cmd_name;
        bool has_value = req.has_value;
        uint32_t value = req.value;
        unsigned timeout_ms = req.timeout_ms;
        const char *err = NULL;

        /* Stop commands only clear latches; they are always valid and never
         * need a value. Handled here so the whole command surface lives in
         * one place. */
        if (err == NULL &&
            (strcmp(cmd_name, "stopmotion") == 0 ||
             strcmp(cmd_name, "stopmassage") == 0)) {
            motion_handle(cmd_name, 0);
            /* stopmassage also cancels a running full-body program. The bed
             * has no dedicated cancel frame (all four candidate stop frames
             * were verified ineffective on hardware). Zeroing both wave
             * massage sliders stops the program's motors without moving the
             * bed's positions. Sent unconditionally: the bed reports no
             * active program, so we cannot know one is running. Report
             * failure loudly if the link is down so the cancel isn't silently
             * skipped. */
            if (strcmp(cmd_name, "stopmassage") == 0) {
                esp_err_t head_err = bedrest_send_command("headmassage",
                                                          true, 0);
                esp_err_t foot_err = bedrest_send_command("footmassage",
                                                          true, 0);
                if (head_err != ESP_OK || foot_err != ESP_OK) {
                    esp_err_t first = head_err != ESP_OK ? head_err : foot_err;
                    mqtt_publish_cmd_response(cmd_name, false,
                                              esp_err_to_name(first));
                    return;
                }
            }
            mqtt_publish_cmd_response(cmd_name, true, NULL);
            return;
        }

        /* OTA commands: check/install firmware from the configured release
         * feed. Dispatched before bed-command lookup so they never collide
         * with the bed protocol surface. */
        if (err == NULL &&
            (strcmp(cmd_name, "check_update") == 0 ||
             strcmp(cmd_name, "install_update") == 0)) {
            mqtt_ota_handle_command(cmd_name);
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
             * A later stopmotion/stopmassage clears the latch. The
             * packet itself was already sent above. */
            motion_handle(cmd_name, timeout_ms);
        }

        if (err != NULL) {
            ESP_LOGW(TAG, "Command rejected: %s (%s)", cmd_name, err);
            mqtt_publish_cmd_response(cmd_name, false, err);
        } else {
            mqtt_publish_cmd_response(cmd_name, true, NULL);
        }
    }
}
