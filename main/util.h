/**
 * Small shared helpers for the BedREST application code.
 *
 * Host-testable: no ESP-IDF dependencies (uses only stdio/stdarg), so it can
 * be compiled into unit tests too.
 */
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/** Length of a MAC address in bytes. Used for every raw-MAC buffer, copy and
 *  comparison so no call site hardcodes the number. */
#define BEDREST_MAC_BYTES 6

/** Format into buf, returning false if the result would truncate. Internal
 *  buffers are sized for the validated input limits; this makes any future
 *  size change fail loudly instead of emitting a truncated value. */
static inline bool bedrest_fmt_or_fail(char *buf, size_t size,
                                       const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < size;
}