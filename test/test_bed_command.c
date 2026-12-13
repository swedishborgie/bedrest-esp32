/**
 * Host-side unit tests for the BedREST protocol encoder.
 *
 * Build & run without ESP-IDF:
 *   cc -I components/bedrest_protocol/include test_bed_command.c \
 *      components/bedrest_protocol/bed_command.c -o /tmp/test_bed && /tmp/test_bed
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bedrest_protocol.h"

static void expect_bytes(const char *what, const uint8_t *got, size_t got_len,
                         const uint8_t *want, size_t want_len) {
    if (got_len != want_len || memcmp(got, want, want_len) != 0) {
        printf("FAIL %s: got", what);
        for (size_t i = 0; i < got_len; i++) printf(" %02x", got[i]);
        printf("\n                    want");
        for (size_t i = 0; i < want_len; i++) printf(" %02x", want[i]);
        printf("\n");
        assert(0);
    }
}

static void test_fixed_commands(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];

    size_t n = bedrest_encode_fixed("flat", buf, sizeof(buf));
    const uint8_t want[] = { 0x55, 0x05, 0x50 };
    expect_bytes("flat", buf, n, want, sizeof(want));

    n = bedrest_encode_fixed("zerog", buf, sizeof(buf));
    const uint8_t want_zg[] = { 0x55, 0x15, 0x40 };
    expect_bytes("zerog", buf, n, want_zg, sizeof(want_zg));

    /* lighttoggle is 2 bytes in the JS source. */
    n = bedrest_encode_fixed("lighttoggle", buf, sizeof(buf));
    const uint8_t want_lt[] = { 0x55, 0x5B };
    expect_bytes("lighttoggle", buf, n, want_lt, sizeof(want_lt));

    /* stopmotion: FF AA. */
    n = bedrest_encode_fixed("stopmotion", buf, sizeof(buf));
    const uint8_t want_sm[] = { 0x55, 0xFF, 0xAA };
    expect_bytes("stopmotion", buf, n, want_sm, sizeof(want_sm));

    /* Unknown command -> 0. */
    assert(bedrest_encode_fixed("nope", buf, sizeof(buf)) == 0);
}

static void test_arg_commands(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];

    /* headposition 50 (0x32): template 55 51 00 00, arg at pos 2, checksum
     * XOR of all but last: 0x55 ^ 0x51 ^ 0x32 = 0x36. */
    size_t n = bedrest_encode_arg("headposition", 0x32, buf, sizeof(buf));
    const uint8_t want[] = { 0x55, 0x51, 0x32, 0x36 };
    expect_bytes("headposition=0x32", buf, n, want, sizeof(want));

    /* headposition bounds: 0 and 100 (0x64) ok, 101 rejected. */
    assert(bedrest_encode_arg("headposition", 0, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("headposition", 0x64, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("headposition", 0x65, buf, sizeof(buf)) == 0);

    /* lighttimer: 2-byte arg, no checksum byte computed (fills packet). */
    n = bedrest_encode_arg("lighttimer", 0x1234, buf, sizeof(buf));
    const uint8_t want_timer[] = { 0x55, 0x5F, 0x12, 0x34 };
    expect_bytes("lighttimer=0x1234", buf, n, want_timer, sizeof(want_timer));

    /* fullbodymassage: arg at position 1. */
    n = bedrest_encode_arg("fullbodymassage", 0x41, buf, sizeof(buf));
    /* Checksum is XOR of all bytes except the trailing one: 0x55 ^ 0x41 = 0x14. */
    const uint8_t want_fb[] = { 0x55, 0x41, 0x14 };
    expect_bytes("fullbodymassage=0x41", buf, n, want_fb, sizeof(want_fb));
    assert(bedrest_encode_arg("fullbodymassage", 0x40, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("fullbodymassage", 0x45, buf, sizeof(buf)) == 0);

    /* Massage levels capped at 10 (0x0a). */
    assert(bedrest_encode_arg("headmassage", 10, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("headmassage", 11, buf, sizeof(buf)) == 0);

    /* Light brightness max 0x7c. */
    assert(bedrest_encode_arg("lightbrightness", 0x7c, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("lightbrightness", 0x7d, buf, sizeof(buf)) == 0);

    /* Unknown command -> 0. */
    assert(bedrest_encode_arg("nope", 1, buf, sizeof(buf)) == 0);
}

int main(void) {
    test_fixed_commands();
    test_arg_commands();
    printf("All protocol tests passed.\n");
    return 0;
}