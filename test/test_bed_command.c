/**
 * Host-side unit tests for the BedREST protocol encoder and decoder.
 *
 * Build & run without ESP-IDF:
 *   cc -I components/bedrest_protocol/include test_bed_command.c \
 *      components/bedrest_protocol/bed_command.c -o /tmp/test_bed && /tmp/test_bed
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <inttypes.h>

#include "bedrest_command_parse.h"
#include "bedrest_protocol.h"
#include "cJSON.h"
#include "ha_discovery.h"
/* Pure OTA version comparison (components/ota_update/src/version_compare.c
 * is compiled into this test too; see Makefile). */
#include "ota_update_version.h"

static int g_failures;

static void expect_bytes(const char *what, const uint8_t *got, size_t got_len,
                         const uint8_t *want, size_t want_len) {
    if (got_len != want_len || memcmp(got, want, want_len) != 0) {
        printf("FAIL %s: got", what);
        for (size_t i = 0; i < got_len; i++) printf(" %02x", got[i]);
        printf("\n                    want");
        for (size_t i = 0; i < want_len; i++) printf(" %02x", want[i]);
        printf("\n");
        g_failures++;
    }
}

static void expect_true(const char *what, bool cond) {
    if (!cond) {
        printf("FAIL %s\n", what);
        g_failures++;
    }
}

/* ---- fixed commands ---- */

static void test_fixed_commands(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];

    size_t n = bedrest_encode_fixed("flat", buf, sizeof(buf));
    const uint8_t want[] = { 0x55, 0x05, 0x50 };
    expect_bytes("flat", buf, n, want, sizeof(want));

    n = bedrest_encode_fixed("zerog", buf, sizeof(buf));
    const uint8_t want_zg[] = { 0x55, 0x15, 0x40 };
    expect_bytes("zerog", buf, n, want_zg, sizeof(want_zg));

    /* lighttoggle: 55 5b 00 0e — the bed expects a data byte plus
     * checksum (XOR of all preceding bytes = 0x55 ^ 0x5b = 0x0e). */
    n = bedrest_encode_fixed("lighttoggle", buf, sizeof(buf));
    const uint8_t want_lt[] = { 0x55, 0x5B, 0x00, 0x0E };
    expect_bytes("lighttoggle", buf, n, want_lt, sizeof(want_lt));

    /* stopmotion: FF AA. */
    n = bedrest_encode_fixed("stopmotion", buf, sizeof(buf));
    const uint8_t want_sm[] = { 0x55, 0xFF, 0xAA };
    expect_bytes("stopmotion", buf, n, want_sm, sizeof(want_sm));

    /* Unknown command -> 0. */
    assert(bedrest_encode_fixed("nope", buf, sizeof(buf)) == 0);
}

/** Every fixed command from bedrest.js commandList must round-trip exactly. */
static void test_all_fixed_commands_match_js(void) {
    struct { const char *name; const char *hex; } table[] = {
        { "antisnore",         "551643" },
        { "flat",              "550550" },
        { "footdown",          "550451" },
        { "footup",            "550257" },
        { "headdown",          "550356" },
        { "headup",            "550154" },
        { "memrecall1",        "551100" },
        { "memrecall2",        "551200" },
        { "memrecall3",        "551300" },
        { "memrecall4",        "551400" },
        { "memsave1",          "552100" },
        { "memsave2",          "552200" },
        { "memsave3",          "552300" },
        { "memsave4",          "552400" },
        { "massagefootdown",   "553461" },
        { "massagefootup",     "553267" },
        { "massageheaddown",   "553366" },
        { "massageheadup",     "553164" },
        { "stopmotion",        "55FFAA" },
        { "stoptimer",         "550001" },
        { "lighttoggle",       "555B000E" },
        { "zerog",             "551540" },
        { "stopmassage",       "553560" },
    };
    uint8_t buf[BEDREST_CMD_MAX_LEN];
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        size_t want_len = strlen(table[i].hex) / 2;
        uint8_t want[BEDREST_CMD_MAX_LEN];
        for (size_t b = 0; b < want_len; b++) {
            unsigned byte;
            sscanf(table[i].hex + 2 * b, "%2x", &byte);
            want[b] = (uint8_t)byte;
        }
        size_t n = bedrest_encode_fixed(table[i].name, buf, sizeof(buf));
        expect_true(table[i].name, n == want_len);
        char what[64];
        snprintf(what, sizeof(what), "fixed:%s", table[i].name);
        expect_bytes(what, buf, n, want, want_len);
    }
}

/** NULL / tiny-buffer guards. */
static void test_fixed_edge_cases(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];
    assert(bedrest_encode_fixed(NULL, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_fixed("flat", NULL, sizeof(buf)) == 0);
    /* Buffer smaller than the packet -> rejected. */
    assert(bedrest_encode_fixed("flat", buf, 2) == 0);
    /* Exact-size buffer works. */
    assert(bedrest_encode_fixed("lighttoggle", buf, 4) == 4);
    /* One byte short -> rejected. */
    assert(bedrest_encode_fixed("lighttoggle", buf, 3) == 0);
}

/* ---- argument commands ---- */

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

    /* fullbodymassage: 55 41..44 (program byte in the cmd slot), matching
     * bedrest.js and the Reverie app's Service108 massageToLevel(1..4).
     * 0x41: checksum 0x55 ^ 0x41 = 0x14. */
    n = bedrest_encode_arg("fullbodymassage", 0x41, buf, sizeof(buf));
    const uint8_t want_fb[] = { 0x55, 0x41, 0x14 };
    expect_bytes("fullbodymassage=0x41", buf, n, want_fb, sizeof(want_fb));
    n = bedrest_encode_arg("fullbodymassage", 0x44, buf, sizeof(buf));
    const uint8_t want_fb_max[] = { 0x55, 0x44, 0x11 };
    expect_bytes("fullbodymassage=0x44", buf, n, want_fb_max,
                 sizeof(want_fb_max));
    /* Out-of-range presets are rejected (0x40 is not a program). */
    assert(bedrest_encode_arg("fullbodymassage", 0x40, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("fullbodymassage", 0x45, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("fullbodymassage", 0, buf, sizeof(buf)) == 0);

    /* Massage levels capped at 10 (0x0a). */
    assert(bedrest_encode_arg("headmassage", 10, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("headmassage", 11, buf, sizeof(buf)) == 0);

    /* Light brightness max 0x7c. */
    assert(bedrest_encode_arg("lightbrightness", 0x7c, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("lightbrightness", 0x7d, buf, sizeof(buf)) == 0);

    /* Unknown command -> 0. */
    assert(bedrest_encode_arg("nope", 1, buf, sizeof(buf)) == 0);
}

/** Checksum property: for every single-byte-arg command and every in-range
 *  value, the trailing byte equals XOR of all preceding bytes (matches
 *  bedrest.js). Also verifies byte-order of the 2-byte lighttimer arg. */
static void test_arg_checksum_property(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];
    for (size_t i = 0; i < bedrest_arg_cmd_count(); i++) {
        const bedrest_arg_cmd_t *cmd = bedrest_arg_cmd_at(i);
        for (uint32_t v = cmd->min; v <= cmd->max; v++) {
            size_t n = bedrest_encode_arg(cmd->name, v, buf, sizeof(buf));
            char what[64];
            snprintf(what, sizeof(what), "%s=%u len", cmd->name, (unsigned)v);
            expect_true(what, n == cmd->len);
            if (n != cmd->len) {
                continue;
            }
            /* Template bytes outside the arg slot must be preserved. */
            for (size_t b = 0; b < cmd->len; b++) {
                bool in_arg = (b >= cmd->arg_pos && b < cmd->arg_pos + cmd->arg_len);
                if (!in_arg && b != cmd->len - 1) {
                    expect_true(what, buf[b] == cmd->command[b]);
                }
            }
            /* Argument injected big-endian for 2-byte args. */
            if (cmd->arg_len == 2) {
                expect_true(what, buf[cmd->arg_pos] == ((v >> 8) & 0xFF));
                expect_true(what, buf[cmd->arg_pos + 1] == (v & 0xFF));
            } else {
                /* Single-byte arg: trailing checksum = XOR of the rest. */
                uint8_t sum = 0;
                for (size_t b = 0; b < cmd->len - 1; b++) sum ^= buf[b];
                expect_true(what, buf[cmd->len - 1] == sum);
            }
        }
    }
}

static void test_arg_edge_cases(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];
    assert(bedrest_encode_arg(NULL, 1, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("headposition", 1, NULL, sizeof(buf)) == 0);
    /* Buffer too small. */
    assert(bedrest_encode_arg("headposition", 1, buf, 3) == 0);
    assert(bedrest_encode_arg("lighttimer", 1, buf, 3) == 0);
    /* lighttimer full range. */
    assert(bedrest_encode_arg("lighttimer", 0xFFFF, buf, sizeof(buf)) == 4);
    assert(bedrest_encode_arg("lighttimer", 0x10000, buf, sizeof(buf)) == 0);
    /* Iteration API bounds. */
    assert(bedrest_arg_cmd_at(bedrest_arg_cmd_count()) == NULL);
}

/* ---- MQTT command JSON dispatch (mirrors main.c handle_command_json) ---- */

/**
 * The firmware parses {"cmd":"name","value":N} payloads with decimal values
 * and encodes them. Verify the encoder accepts every documented in-range
 * value, including the edges.
 */
static void test_mqtt_decimal_value_conversion(void) {
    uint8_t buf[BEDREST_CMD_MAX_LEN];

    struct { const char *cmd; uint32_t value; } cases[] = {
        { "headposition", 0 },
        { "headposition", 100 },
        { "headposition", 50 },
        { "footmassage", 10 },
        { "lightbrightness", 124 },
        { "lighttimer", 65535 },
        { "fullbodymassage", 0x41 },
        { "fullbodymassage", 0x42 },
        { "fullbodymassage", 0x43 },
        { "fullbodymassage", 0x44 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char what[80];
        snprintf(what, sizeof(what), "dec:%s=%" PRIu32, cases[i].cmd, cases[i].value);
        size_t n = bedrest_encode_arg(cases[i].cmd, cases[i].value, buf, sizeof(buf));
        expect_true(what, n > 0);
    }

    /* Out-of-range values must be rejected by the encoder. */
    assert(bedrest_encode_arg("headposition", 101, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("footmassage", 11, buf, sizeof(buf)) == 0);
    assert(bedrest_encode_arg("fullbodymassage", 0x45, buf, sizeof(buf)) == 0);
}


/* ---- Home Assistant discovery config generation ---- */

static void test_ha_discovery_number(void) {
    char out[HA_DISCOVERY_MAX_LEN];
    ha_discovery_entity_t e = {
        .base_topic = "bedrest/alice",
        .component = "number",
        .object_id = "head_position",
        .name = "Head Position",
        .attr = "head_pos",
        .min_val = 0,
        .max_val = 100,
        .device_id = "bedrest_alice",
        .device_name = "alice Bed",
    };
    size_t n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("number: produced output", n > 0);
    expect_true("number: base topic", strstr(out, "\"~\":\"bedrest/alice\"") != NULL);
    expect_true("number: command topic", strstr(out, "\"cmd_t\":\"~/cmd\"") != NULL);
    expect_true("number: state topic", strstr(out, "\"stat_t\":\"~/state/head_pos\"") != NULL);
    expect_true("number: range", strstr(out, "\"min\":0,\"max\":100") != NULL);
    /* Without a command template HA publishes the bare slider value and the
     * firmware rejects it; cmd_tpl wraps it into {"cmd":...,"value":...}.
     * With cmd_name unset, object_id is used as the wire name. */
    expect_true("number: cmd_tpl falls back to object_id",
                strstr(out, "\\\"cmd\\\":\\\"head_position\\\"") != NULL);
    e.cmd_name = "headposition";
    n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("number+cmd_name: produced output", n > 0);
    expect_true("number: cmd_tpl wraps value",
                strstr(out, "\"cmd_tpl\":\"{\\\"cmd\\\":\\\"headposition\\\","
                           "\\\"value\\\":{{ value }}}\"") != NULL);
    e.cmd_name = NULL;
    expect_true("number: device id",
                strstr(out, "\"identifiers\":[\"bedrest_alice\"]") != NULL);
    /* HA 2023.4+ dropped the short-form plural device "names": configs with
     * it are rejected outright and no entities appear. */
    expect_true("number: device name",
                strstr(out, "\"name\":\"alice Bed\"") != NULL);
    expect_true("number: no plural names", strstr(out, "\"names\"") == NULL);
    expect_true("number: unique id", strstr(out, "\"uniq_id\":\"bedrest_alice_head_position\"") != NULL);

    /* Missing attr must fail. */
    e.attr = NULL;
    expect_true("number: no attr rejected", ha_discovery_config(out, sizeof(out), &e) == 0);
}

static void test_ha_discovery_button(void) {
    char out[HA_DISCOVERY_MAX_LEN];
    ha_discovery_entity_t e = {
        .base_topic = "bedrest/alice",
        .component = "button",
        .object_id = "flat",
        .name = "Flat",
        .device_id = "bedrest_alice",
        .device_name = "alice Bed",
    };
    size_t n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("button: produced output", n > 0);
    /* The payload is JSON-escaped inside the config: pl_prs (HA's
     * payload_press abbreviation) holds the string {"cmd":"flat"} with its
     * quotes escaped. An earlier pl_cmd key was silently dropped and HA fell
     * back to publishing "PRESS", which the firmware rejects. */
    expect_true("button: payload",
                strstr(out, "\\\"cmd\\\":\\\"flat\\\"") != NULL);
    expect_true("button: pl_prs key", strstr(out, "\"pl_prs\"") != NULL);

    /* With timeout the payload carries timeout_ms. */
    e.timeout_ms = 3000;
    n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("button+timeout: produced output", n > 0);
    expect_true("button+timeout: payload",
                strstr(out, "timeout_ms\\\":3000") != NULL);
}

static void test_ha_discovery_select_and_availability(void) {
    char out[HA_DISCOVERY_MAX_LEN];
    ha_discovery_entity_t e = {
        .base_topic = "bedrest/alice",
        .component = "select",
        .object_id = "fullbodymassage",
        .name = "Full Body Massage",
        .options_json = "[\"65\",\"66\",\"67\",\"68\"]",
        .device_id = "bedrest_alice",
        .device_name = "alice Bed",
    };
    size_t n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("select: produced output", n > 0);
    expect_true("select: options", strstr(out, "\"options\":[\"65\",\"66\",\"67\",\"68\"]") != NULL);
    /* cmd_tpl (command_template; pl_tpl is not an HA abbreviation and was
     * dropped) holds {"cmd":"fullbodymassage","value":{{ value }}}. */
    expect_true("select: cmd_tpl",
                strstr(out, "\\\"value\\\":{{ value }}") != NULL);
    expect_true("select: no pl_tpl", strstr(out, "pl_tpl") == NULL);

    /* Bad options must fail. */
    e.options_json = "65";
    expect_true("select: bad options rejected",
                ha_discovery_config(out, sizeof(out), &e) == 0);

    /* Availability binary_sensor. */
    e.component = "binary_sensor";
    e.object_id = "availability";
    e.name = "Bed Connectivity";
    e.options_json = NULL;
    n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("avail: produced output", n > 0);
    expect_true("avail: state topic", strstr(out, "\"stat_t\":\"~/availability\"") != NULL);
    expect_true("avail: payloads",
                strstr(out, "\"pl_on\":\"online\",\"pl_off\":\"offline\"") != NULL);

    /* Unsupported component must fail. */
    e.component = "light";
    expect_true("unknown component rejected",
                ha_discovery_config(out, sizeof(out), &e) == 0);
}

/* ---- JSON escaping / injection safety (cJSON-based discovery) ---- */

/** Parse `doc` and verify every string value is well-formed enough that a
 *  naive quote-injection can't terminate it early. We assert the document
 *  parses as valid JSON, which is the real guarantee: any unescaped quote
 *  in a value would make cJSON_Parse fail or mis-parse. */
static void test_ha_discovery_escaping(void) {
    char out[HA_DISCOVERY_MAX_LEN];

    /* Hostile label with quotes, backslashes and control characters. */
    ha_discovery_entity_t e = {
        .base_topic = "bedrest/evil\"\\\u0001",
        .component = "button",
        .object_id = "cmd\"x",
        .name = "Bad \"name\" \\ \n",
        .device_id = "dev\"id",
        .device_name = "dn\"me",
    };
    size_t n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("escape: produced output", n > 0);
    /* The whole document must re-parse as valid JSON. */
    cJSON *doc = cJSON_Parse(out);
    expect_true("escape: doc parses", doc != NULL);
    if (doc != NULL) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(doc, "name");
        expect_true("escape: name round-trips",
                    cJSON_IsString(name) &&
                    strcmp(name->valuestring, e.name) == 0);
        const cJSON *dev = cJSON_GetObjectItemCaseSensitive(doc, "device");
        expect_true("escape: device present", dev != NULL);
        if (dev != NULL) {
            const cJSON *ids = cJSON_GetObjectItemCaseSensitive(dev, "identifiers");
            expect_true("escape: ids round-trip",
                        cJSON_IsArray(ids) && cJSON_GetArraySize(ids) == 1 &&
                        strcmp(cJSON_GetArrayItem(ids, 0)->valuestring,
                               e.device_id) == 0);
        }
        cJSON_Delete(doc);
    }

    /* Button payload with a quote in the object id must stay one string. */
    e.object_id = "a\"b";
    n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("escape: button with quote produced output", n > 0);
    doc = cJSON_Parse(out);
    expect_true("escape: button doc parses", doc != NULL);
    if (doc != NULL) {
        const cJSON *pl = cJSON_GetObjectItemCaseSensitive(doc, "pl_prs");
        expect_true("escape: pl_prs is string", cJSON_IsString(pl));
        if (cJSON_IsString(pl)) {
            /* The inner payload must itself be valid JSON. */
            cJSON *inner = cJSON_Parse(pl->valuestring);
            expect_true("escape: inner payload parses", inner != NULL);
            if (inner != NULL) {
                const cJSON *cmd =
                    cJSON_GetObjectItemCaseSensitive(inner, "cmd");
                expect_true("escape: inner cmd round-trips",
                            cJSON_IsString(cmd) &&
                            strcmp(cmd->valuestring, "a\"b") == 0);
                cJSON_Delete(inner);
            }
        }
        cJSON_Delete(doc);
    }

    /* Select options_json that is valid JSON but contains quotes/backslashes. */
    e.component = "select";
    e.object_id = "sel";
    e.options_json = "[\"a\\\"b\",\"c\\\\d\"]"; /* ["a\"b","c\\d"] */
    n = ha_discovery_config(out, sizeof(out), &e);
    expect_true("escape: select produced output", n > 0);
    doc = cJSON_Parse(out);
    expect_true("escape: select doc parses", doc != NULL);
    if (doc != NULL) {
        const cJSON *opts = cJSON_GetObjectItemCaseSensitive(doc, "options");
        expect_true("escape: options array",
                    cJSON_IsArray(opts) && cJSON_GetArraySize(opts) == 2 &&
                    strcmp(cJSON_GetArrayItem(opts, 0)->valuestring,
                           "a\"b") == 0);
        cJSON_Delete(doc);
    }

    /* Non-array options_json must still be rejected. */
    e.options_json = "{\"a\":1}";
    expect_true("escape: object options rejected",
                ha_discovery_config(out, sizeof(out), &e) == 0);
}

/* ---- command request parsing (components/bedrest_protocol/command_parse.c) ---- */

#define PARSE_MIN_MS 200u
#define PARSE_MAX_MS 120000u

/** Run one parse case; `payload` is copied so callers can pass literals. */
static bedrest_parse_err_t parse_one(const char *payload, size_t buf_size,
                                     bedrest_command_req_t *req) {
    char buf[256];
    assert(strlen(payload) < sizeof(buf));
    memcpy(buf, payload, strlen(payload) + 1);
    (void)buf_size;
    return bedrest_parse_command(buf, sizeof(buf), PARSE_MIN_MS, PARSE_MAX_MS,
                                 req);
}

static void test_parse_ok_forms(void) {
    bedrest_command_req_t req;

    /* Bare command name: rewritten in place into JSON form. */
    expect_true("parse: bare flat", parse_one("flat", 0, &req) == BEDREST_CMD_PARSE_OK);
    expect_true("parse: bare name result",
                strcmp(req.cmd_name, "flat") == 0);
    expect_true("parse: bare name no value", !req.has_value);
    expect_true("parse: bare name no timeout", req.timeout_ms == 0);

    /* Bare parameterized command (known via the arg table). */
    expect_true("parse: bare headposition",
                parse_one("headposition", 0, &req) == BEDREST_CMD_PARSE_OK);
    expect_true("parse: bare arg name result",
                strcmp(req.cmd_name, "headposition") == 0);

    /* Plain JSON object. */
    expect_true("parse: plain json",
                parse_one("{\"cmd\":\"zerog\"}", 0, &req) == BEDREST_CMD_PARSE_OK);
    expect_true("parse: plain json name",
                strcmp(req.cmd_name, "zerog") == 0);

    /* Value as number and as decimal string. */
    expect_true("parse: numeric value",
                parse_one("{\"cmd\":\"headposition\",\"value\":50}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
    expect_true("parse: numeric value result",
                req.has_value && req.value == 50);
    expect_true("parse: string value",
                parse_one("{\"cmd\":\"headposition\",\"value\":\"100\"}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
    expect_true("parse: string value result",
                req.has_value && req.value == 100);

    /* Timeout accepted inside the window. */
    expect_true("parse: timeout ok",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":3000}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
    expect_true("parse: timeout result", req.timeout_ms == 3000);

    /* All three members at once. */
    expect_true("parse: full form",
                parse_one("{\"cmd\":\"headup\",\"value\":1,\"timeout_ms\":200}",
                          0, &req) == BEDREST_CMD_PARSE_OK);

    /* Boundary values. */
    expect_true("parse: value 0",
                parse_one("{\"cmd\":\"headposition\",\"value\":0}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
    expect_true("parse: uint32 max",
                parse_one("{\"cmd\":\"lighttimer\",\"value\":4294967295}", 0,
                          &req) == BEDREST_CMD_PARSE_OK);
    expect_true("parse: timeout min boundary",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":200}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
    expect_true("parse: timeout max boundary",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":120000}", 0, &req) ==
                    BEDREST_CMD_PARSE_OK);
}

static void test_parse_rejects(void) {
    bedrest_command_req_t req;

    expect_true("parse: garbage rejected",
                parse_one("not json at all", 0, &req) ==
                    BEDREST_CMD_PARSE_INVALID_JSON);
    expect_true("parse: unknown bare name rejected",
                parse_one("nosuchcommand", 0, &req) ==
                    BEDREST_CMD_PARSE_INVALID_JSON);
    expect_true("parse: json without cmd rejected",
                parse_one("{\"value\":5}", 0, &req) ==
                    BEDREST_CMD_PARSE_MISSING_CMD);
    expect_true("parse: empty cmd rejected",
                parse_one("{\"cmd\":\"\"}", 0, &req) ==
                    BEDREST_CMD_PARSE_MISSING_CMD);

    /* Value range / type errors. */
    expect_true("parse: fractional value rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":1.5}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_RANGE);
    expect_true("parse: negative value rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":-1}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_RANGE);
    expect_true("parse: over-uint32 value rejected",
                parse_one("{\"cmd\":\"lighttimer\",\"value\":4294967296}", 0,
                          &req) == BEDREST_CMD_PARSE_VALUE_RANGE);
    expect_true("parse: hex string rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":\"0x10\"}", 0,
                          &req) == BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL);
    /* Regression: strtoul wraps on 32-bit targets; huge values must be
     * rejected rather than aliasing to a valid small one (they did before
     * the strtoull fix). Both the quoted and unquoted forms are covered:
     * cJSON parses bare integers as doubles, so the numeric literal takes
     * the VALUE_RANGE path instead. */
    expect_true("parse: wrap-around string rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":"
                          "\"18446744073709551616\"}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL);
    expect_true("parse: wrap-around number rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":"
                          "18446744073709551616}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_RANGE);
    expect_true("parse: empty string value rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":\"\"}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL);
    expect_true("parse: bool value rejected",
                parse_one("{\"cmd\":\"headposition\",\"value\":true}", 0, &req) ==
                    BEDREST_CMD_PARSE_VALUE_NOT_NUMBER);

    /* Timeout window errors. */
    expect_true("parse: timeout below min rejected",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":199}", 0, &req) ==
                    BEDREST_CMD_PARSE_TIMEOUT_RANGE);
    expect_true("parse: timeout above max rejected",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":120001}", 0, &req) ==
                    BEDREST_CMD_PARSE_TIMEOUT_RANGE);
    expect_true("parse: non-numeric timeout rejected",
                parse_one("{\"cmd\":\"headup\",\"timeout_ms\":\"3s\"}", 0, &req) ==
                    BEDREST_CMD_PARSE_TIMEOUT_RANGE);

    /* NULL guards. */
    bedrest_command_req_t r2;
    expect_true("parse: NULL buf rejected",
                bedrest_parse_command(NULL, 64, PARSE_MIN_MS, PARSE_MAX_MS, &r2) ==
                    BEDREST_CMD_PARSE_INVALID_JSON);
    expect_true("parse: NULL out rejected",
                bedrest_parse_command("flat", 64, PARSE_MIN_MS, PARSE_MAX_MS,
                                      NULL) == BEDREST_CMD_PARSE_INVALID_JSON);
}

/* ---- OTA version comparison (pure function from ota_update component) ---- */
static void test_ota_version_compare(void) {
    /* Linked from components/ota_update/src/version_compare.c (pure C). */

    expect_true("ota: equal versions", bedrest_ota_compare_versions("0.1.42", "v0.1.42") == 0);
    expect_true("ota: newer patch",
                bedrest_ota_compare_versions("0.1.41", "0.1.42") < 0);
    expect_true("ota: older patch",
                bedrest_ota_compare_versions("0.1.43", "0.1.42") > 0);
    expect_true("ota: newer minor",
                bedrest_ota_compare_versions("0.1.99", "0.2.0") < 0);
    expect_true("ota: newer major",
                bedrest_ota_compare_versions("0.9.9", "1.0.0") < 0);
    expect_true("ota: v-prefix tags compare equal to plain",
                bedrest_ota_compare_versions("v1.2.3", "1.2.3") == 0);
    /* Malformed input must never look newer than a valid version. */
    expect_true("ota: malformed current never newer",
                bedrest_ota_compare_versions("garbage", "0.1.0") <= 0);
    expect_true("ota: malformed tag never triggers update",
                bedrest_ota_compare_versions("0.1.0", "not-a-version") > 0);
    expect_true("ota: both malformed = equal",
                bedrest_ota_compare_versions("junk", "more-junk") == 0);
    /* Two-digit components must not confuse the parser. */
    expect_true("ota: 0.10 > 0.9",
                bedrest_ota_compare_versions("0.9.0", "0.10.0") < 0);

    /* Components beyond uint32 must be rejected, not silently accepted or
     * clamped: strtoul saturates at ULONG_MAX with ERANGE on 32-bit targets
     * (ESP32-S3 is ILP32), while on LP64 hosts such values parse fine and
     * are caught by the explicit bound instead. Either way the parser must
     * refuse them, or a tag like this would masquerade as a huge version
     * and trigger a bogus update. */
    uint32_t maj = 12345, min = 0, pat = 0;
    expect_true("ota: overflowing major rejected",
                !bedrest_ota_parse_version("99999999999.1.0", &maj, &min, &pat));
    expect_true("ota: overflowing minor rejected",
                !bedrest_ota_parse_version("1.99999999999.0", &maj, &min, &pat));
    expect_true("ota: overflowing patch rejected",
                !bedrest_ota_parse_version("1.0.99999999999", &maj, &min, &pat));
    expect_true("ota: just-over-uint32 major rejected",
                !bedrest_ota_parse_version("4294967296.0.0", &maj, &min, &pat));
    /* Values that do fit must still parse (guards against over-rejection). */
    expect_true("ota: UINT32_MAX component parses",
                bedrest_ota_parse_version("4294967295.0.1", &maj, &min, &pat) &&
                maj == 4294967295u);
    /* An overflowing tag must never read as newer than the firmware. */
    expect_true("ota: overflowing tag never triggers update",
                bedrest_ota_compare_versions("0.1.0", "99999999999.0.0") > 0);
}

int main(void) {
    test_fixed_commands();
    test_all_fixed_commands_match_js();
    test_fixed_edge_cases();
    test_arg_commands();
    test_arg_checksum_property();
    test_arg_edge_cases();
    test_mqtt_decimal_value_conversion();
    test_ha_discovery_number();
    test_ha_discovery_button();
    test_ha_discovery_select_and_availability();
    test_ha_discovery_escaping();
    test_ota_version_compare();
    test_parse_ok_forms();
    test_parse_rejects();
    if (g_failures) {
        printf("%d test failure(s).\n", g_failures);
        return 1;
    }
    printf("All protocol tests passed.\n");
    return 0;
}
