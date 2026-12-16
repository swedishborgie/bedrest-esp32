/**
 * BedREST protocol: command tables and packet encoding for Reverie
 * MotionSIGNATURE beds.
 *
 * Ported from bedrest.js (commandList / commandListWithArgs). This file has
 * no ESP-IDF dependencies so it can be compiled into host unit tests too.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum length of a single bed command packet (lighttimer is 5 bytes). */
#define BEDREST_CMD_MAX_LEN 8

/* Wire-protocol limits for the parameterized position/massage commands.
 * Single source of truth: ARG_COMMANDS in bed_command.c enforces these via
 * min/max; ha_discovery_publish.c sizes the HA number entities and
 * motion_control.c the position-limit auto-stop from them. The values match
 * bedrest.js / the 0x51-0x54 ranges. */
#define BED_POSITION_MIN 0
#define BED_POSITION_MAX 100 /* headposition/footposition (0x55 0x51 / 0x52) */
#define BED_MASSAGE_MIN 0
#define BED_MASSAGE_MAX 10   /* headmassage/footmassage (0x55 0x53 / 0x54) */

/* Full-body massage programs 1-4 (fullbodymassage, 0x55 0x41..0x44).
 * Matches bedrest.js (presets 0x41-0x44) and the Reverie app's Service108
 * massageToLevel(1-4). The bed exposes no cancel frame: use stopmassage. */
#define BED_FULLBODY_MIN 0x41
#define BED_FULLBODY_MAX 0x44

/** A fixed, argument-less bed command. */
typedef struct {
    const char *name;
    uint8_t data[BEDREST_CMD_MAX_LEN];
    size_t len;
} bedrest_fixed_cmd_t;

/** A parameterized bed command (e.g. headposition). */
typedef struct {
    const char *name;
    uint32_t min;
    uint32_t max;
    /** Byte offset in the packet where the hex argument is injected. */
    uint8_t arg_pos;
    /** Length of the injected argument (1 or 2 bytes). */
    uint8_t arg_len;
    uint8_t command[BEDREST_CMD_MAX_LEN];
    size_t len;
} bedrest_arg_cmd_t;

/** Lookup and encode an argument-less command. Returns length written, or 0. */
size_t bedrest_encode_fixed(const char *name, uint8_t *out, size_t out_size);

/**
 * Encode a parameterized command with `value` (parsed from hex text by the
 * caller). Bounds-checks against the command's min/max, injects the argument
 * and recomputes the XOR checksum over all but the last byte. Returns length
 * written, or 0 if name unknown / value out of range / buffer too small.
 */
size_t bedrest_encode_arg(const char *name, uint32_t value, uint8_t *out, size_t out_size);

/** Number of parameterized commands (for iteration/tests). */
size_t bedrest_arg_cmd_count(void);
const bedrest_arg_cmd_t *bedrest_arg_cmd_at(size_t idx);

#ifdef __cplusplus
}
#endif