/**
 * Pure version comparison helpers (no ESP-IDF dependencies). Shared between
 * the firmware OTA component and the host unit tests.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Parse "MAJOR.MINOR.PATCH" (optional leading v/V). Returns false on
 *  malformed input. */
bool bedrest_ota_parse_version(const char *s, uint32_t *major, uint32_t *minor,
                               uint32_t *patch);

/** Compare version strings; <0 / 0 / >0 when a is older than / equal to /
 *  newer than b. Malformed input sorts as oldest so it can never trigger an
 *  update. */
int bedrest_ota_compare_versions(const char *a, const char *b);

#ifdef __cplusplus
}
#endif