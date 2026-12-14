/**
 * Pure version comparison for OTA release tags. No ESP-IDF dependencies, so
 * the host unit tests can compile this file directly.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "ota_update_version.h"

bool bedrest_ota_parse_version(const char *s, uint32_t *major, uint32_t *minor,
                               uint32_t *patch) {
    if (s == NULL) {
        return false;
    }
    if (*s == 'v' || *s == 'V') {
        s++;
    }
    char *e;
    unsigned long a = strtoul(s, &e, 10);
    if (e == s || *e != '.') {
        return false;
    }
    s = e + 1;
    unsigned long b = strtoul(s, &e, 10);
    if (e == s || *e != '.') {
        return false;
    }
    s = e + 1;
    unsigned long c = strtoul(s, &e, 10);
    if (e == s || *e != '\0') {
        return false;
    }
    if (a > 0xFFFFFFFFUL || b > 0xFFFFFFFFUL || c > 0xFFFFFFFFUL) {
        return false;
    }
    *major = (uint32_t)a;
    *minor = (uint32_t)b;
    *patch = (uint32_t)c;
    return true;
}

int bedrest_ota_compare_versions(const char *a, const char *b) {
    uint32_t amaj = 0, amin = 0, apat = 0;
    uint32_t bmaj = 0, bmin = 0, bpat = 0;
    bool aok = bedrest_ota_parse_version(a, &amaj, &amin, &apat);
    bool bok = bedrest_ota_parse_version(b, &bmaj, &bmin, &bpat);
    if (!aok && !bok) {
        return 0;
    }
    if (!aok) {
        return -1; /* malformed current version: never "newer" */
    }
    if (!bok) {
        return 1; /* malformed release tag: treated as old, no update */
    }
    if (amaj != bmaj) return (amaj < bmaj) ? -1 : 1;
    if (amin != bmin) return (amin < bmin) ? -1 : 1;
    if (apat != bpat) return (apat < bpat) ? -1 : 1;
    return 0;
}