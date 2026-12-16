/**
 * Command request parsing — see include/bedrest_command_parse.h.
 */
#include "bedrest_command_parse.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#include "bedrest_protocol.h"

/** strlcpy is an ESP-IDF/newlib extension; provide a portable equivalent so
 *  this file also compiles in host unit tests. */
static void copy_str(char *dst, size_t dst_size, const char *src) {
    snprintf(dst, dst_size, "%s", src);
}

/** True if `name` is exactly one of our fixed or parameterized commands. */
static bool is_known_command(const char *name) {
    size_t argc = bedrest_arg_cmd_count();
    for (size_t i = 0; i < argc; i++) {
        if (strcmp(bedrest_arg_cmd_at(i)->name, name) == 0) {
            return true;
        }
    }
    /* Fixed commands: encode_fixed() returns 0 for unknown names. Any
     * scratch buffer >= the longest fixed command works. */
    uint8_t scratch[BEDREST_CMD_MAX_LEN];
    return bedrest_encode_fixed(name, scratch, sizeof(scratch)) > 0;
}

bedrest_parse_err_t bedrest_parse_command(char *buf, size_t buf_size,
                                          unsigned timeout_min_ms,
                                          unsigned timeout_max_ms,
                                          bedrest_command_req_t *out) {
    if (buf == NULL || out == NULL) {
        return BEDREST_CMD_PARSE_INVALID_JSON;
    }

    cJSON *root = cJSON_Parse(buf);
    if (root == NULL && is_known_command(buf)) {
        /* Bare command name: rewrite the buffer in place to the JSON form
         * the parser expects. Safe: `name` just matched a table entry, and
         * all table names are short alphanumeric identifiers. */
        char wrapped[32 + sizeof("{\"cmd\":\"\"}")];
        snprintf(wrapped, sizeof(wrapped), "{\"cmd\":\"%s\"}", buf);
        copy_str(buf, buf_size, wrapped);
        root = cJSON_Parse(buf);
    }
    if (root == NULL) {
        return BEDREST_CMD_PARSE_INVALID_JSON;
    }

    out->has_value = false;
    out->value = 0;
    out->timeout_ms = 0;

    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(cmd) || cmd->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return BEDREST_CMD_PARSE_MISSING_CMD;
    }
    /* Copy: the cJSON tree is deleted before we return, so req.cmd_name
     * must not alias it. Command names are short identifiers; anything
     * longer than the buffer fails closed (strncpy truncation would rename
     * the command to a different valid one). */
    if (strlen(cmd->valuestring) >= sizeof(out->cmd_name)) {
        cJSON_Delete(root);
        return BEDREST_CMD_PARSE_INVALID_JSON;
    }
    strcpy(out->cmd_name, cmd->valuestring);

    /* Optional decimal parameter. */
    cJSON *val = cJSON_GetObjectItemCaseSensitive(root, "value");
    if (val != NULL) {
        if (cJSON_IsNumber(val)) {
            double d = val->valuedouble;
            if (d < 0 || d > (double)UINT32_MAX || d != (double)(uint32_t)d) {
                cJSON_Delete(root);
                return BEDREST_CMD_PARSE_VALUE_RANGE;
            }
            out->value = (uint32_t)d;
            out->has_value = true;
        } else if (cJSON_IsString(val)) {
            /* Accept numeric strings (HA templates sometimes emit these),
             * decimal only — hex is intentionally not supported. Parse with
             * strtoull so values above ULONG_MAX still fail loudly instead
             * of wrapping (32-bit unsigned long would alias 0..UINT32_MAX). */
            char *end = NULL;
            errno = 0;
            unsigned long long v = strtoull(val->valuestring, &end, 10);
            if (end == val->valuestring || *end != '\0' || errno == ERANGE ||
                v > (unsigned long long)UINT32_MAX) {
                cJSON_Delete(root);
                return BEDREST_CMD_PARSE_VALUE_NOT_DECIMAL;
            }
            out->value = (uint32_t)v;
            out->has_value = true;
        } else {
            cJSON_Delete(root);
            return BEDREST_CMD_PARSE_VALUE_NOT_NUMBER;
        }
    }

    /* Optional motion timeout for hold-to-move commands. */
    cJSON *to = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    if (to != NULL) {
        if (!cJSON_IsNumber(to) || to->valuedouble < (double)timeout_min_ms ||
            to->valuedouble > (double)timeout_max_ms) {
            cJSON_Delete(root);
            return BEDREST_CMD_PARSE_TIMEOUT_RANGE;
        }
        out->timeout_ms = (unsigned)to->valuedouble;
    }

    cJSON_Delete(root);
    return BEDREST_CMD_PARSE_OK;
}
