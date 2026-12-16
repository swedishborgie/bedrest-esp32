/**
 * BedREST command request parsing: turns an MQTT command payload into a
 * validated bedrest_command_req_t, or reports why it can't be.
 *
 * Pure logic, no ESP-IDF dependencies (cJSON only), so it is covered by the
 * host unit tests alongside the packet encoder in bedrest_protocol.h. The
 * caller keeps all side effects (BLE send, motion latching, response topics).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Why a command payload was rejected (see bedrest_parse_command). The MQTT
 *  layer maps these to user-facing error strings. */
typedef enum {
    BEDREST_CMD_PARSE_OK = 0,
    /** Not parseable as JSON, and not a known bare command name either. */
    BEDREST_CMD_PARSE_INVALID_JSON,
    /** No "cmd" member, or it is not a non-empty string. */
    BEDREST_CMD_PARSE_MISSING_CMD,
    /** Numeric "value" outside uint32 range or fractional. */
    BEDREST_CMD_PARSE_VALUE_RANGE,
    /** String "value" that is not a plain decimal integer. */
    BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL,
    /** "value" is neither number nor string. */
    BEDREST_CMD_PARSE_VALUE_NOT_NUMBER,
    /** "timeout_ms" present but not a number in [min, max]. */
    BEDREST_CMD_PARSE_TIMEOUT_RANGE,
} bedrest_parse_err_t;

/** A validated command request. `cmd_name` is a copy owned by the caller's
 *  stack frame (command names are short identifiers, well under this cap). */
typedef struct {
    char cmd_name[32];
    bool has_value;     /**< true when a usable "value" was provided */
    uint32_t value;     /**< valid when has_value */
    unsigned timeout_ms;/**< momentary-motion window; 0 when absent */
} bedrest_command_req_t;

/**
 * Parse one command payload from `buf` (NUL-terminated, at least `buf_size`
 * bytes) into `out`.
 *
 * Accepts the JSON forms {"cmd":"..."}, optionally with "value" (number or
 * decimal string) and "timeout_ms" (number within [timeout_min_ms,
 * timeout_max_ms]), plus a bare known command name ("flat"), which is
 * rewritten in place into {"cmd":"flat"} — hence `buf` must be writable.
 *
 * Only structural/validation errors are reported; whether the command exists,
 * takes a value, or needs latching is the caller's business (see
 * bedrest_protocol.h / motion_control). Returns BEDREST_CMD_PARSE_OK on
 * success.
 */
bedrest_parse_err_t bedrest_parse_command(char *buf, size_t buf_size,
                                          unsigned timeout_min_ms,
                                          unsigned timeout_max_ms,
                                          bedrest_command_req_t *out);

#ifdef __cplusplus
}
#endif
