/**
 * Motion latching and watchdog for hold-to-move bed commands.
 *
 * Commands like "headup" latch until a matching stop command arrives; if the
 * release is ever lost (HA restart, WiFi blip) the watchdog force-stops after
 * CONFIG_BEDREST_MOTION_WATCHDOG_MS. Position-limit reached also auto-stops
 * (see motion_position_limit_reached).
 *
 * Thread safety: latch state is written from the MQTT event task and read /
 * cleared from the watchdog task and the NimBLE host task; all accesses go
 * through a critical section inside this module.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/** Result of motion_handle() for one command name. */
typedef enum {
    MOTION_RESULT_UNKNOWN = 0, /**< not a motion command at all */
    MOTION_RESULT_STOPPED,     /**< a stop command; latches cleared */
    MOTION_RESULT_LATCHED,     /**< hold-to-move command latched */
} motion_result_t;

/** Latch bits for the position commands (internal layout, exposed so main.c
 *  can name them when inspecting latch state). */
#define MOTION_BIT_HEADUP    0x01
#define MOTION_BIT_HEADDOWN  0x02
#define MOTION_BIT_FOOTUP    0x04
#define MOTION_BIT_FOOTDOWN  0x08

/** Sends one fixed bed command (e.g. "stopmotion") over BLE. Provided by the
 *  BLE layer in main.c; motion_force_stop calls it when tearing down latched
 *  motion. */
typedef esp_err_t (*motion_send_fn)(const char *cmd_name);

/** Start the watchdog task. `send_stop` is used to send bed stop packets on
 *  force-stop; `on_force_stopped` (may be NULL) is invoked with the reason
 *  after a watchdog-expiry force-stop so the caller can report it.
 *  Call once after BLE is usable. */
void motion_control_start(motion_send_fn send_stop,
                          void (*on_force_stopped)(const char *reason));

/** True if `cmd_name` is a hold-to-move command this module latches (the
 *  caller skips normal value-validated dispatch for these). Stop commands
 *  are handled separately by the caller and return false here. */
bool motion_is_motion_command(const char *cmd_name);

/** Handle one command name that may be a motion command (hold-to-move or
 *  stop). Returns UNKNOWN for anything else, leaving the caller to route it
 *  elsewhere. `timeout_ms` is the effective latch deadline window; 0 means
 *  use the Kconfig watchdog default. */
motion_result_t motion_handle(const char *cmd_name, unsigned timeout_ms);

/** True if any position-direction command is currently latched (the
 *  position-limit auto-stop only applies then). */
bool motion_position_active(void);

/** True if a latched direction-specific motion has hit the end of travel:
 *  `head_pos`/`foot_pos` are the bed's reported positions and each direction
 *  stops when its position reaches that direction's limit
 *  (BED_POSITION_MIN/MAX). */
bool motion_position_limit_reached(uint8_t head_pos, uint8_t foot_pos);

/** Force-stop all latched motion: clears the latch state and, when
 *  `send_stop` is true, sends the matching bed stop packets. `reason` is for
 *  logging only (may be NULL). Safe from any task; concurrent force-stops
 *  collapse into one (the latch is swapped atomically). */
void motion_force_stop(const char *reason, bool send_stop);

/** Accepted hold-to-move timeout window (ms); main.c shows these in the
 *  validation error message when a command falls outside them. */
#define MOTION_TIMEOUT_MIN_MS 200
#define MOTION_TIMEOUT_MAX_MS 120000