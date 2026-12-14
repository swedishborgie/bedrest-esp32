#include "ha_discovery.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/** JSON-escape `in` into `out` (NUL-terminated). Returns false if too small. */
static bool json_escape(const char *in, char *out, size_t out_size) {
    size_t j = 0;
    for (const char *p = in; *p != '\0'; p++) {
        const char *rep = NULL;
        switch (*p) {
        case '"':  rep = "\\\""; break;
        case '\\': rep = "\\\\"; break;
        case '\n': rep = "\\n";  break;
        case '\r': rep = "\\r";  break;
        case '\t': rep = "\\t";  break;
        default: break;
        }
        if (rep != NULL) {
            for (; *rep != '\0'; rep++) {
                if (j + 1 >= out_size) {
                    return false;
                }
                out[j++] = *rep;
            }
        } else {
            if (j + 1 >= out_size) {
                return false;
            }
            out[j++] = *p;
        }
    }
    if (j + 1 > out_size) { /* need room for the NUL */
        return false;
    }
    out[j] = '\0';
    return true;
}

/** Append formatted text at *len, bounded by cap. Returns false if truncated. */
static bool append(char *buf, size_t cap, size_t *len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *len) {
        return false;
    }
    *len += (size_t)n;
    return true;
}

size_t ha_discovery_config(char *out, size_t out_size,
                           const ha_discovery_entity_t *e) {
    if (out == NULL || out_size == 0 || e == NULL || e->base_topic == NULL ||
        e->component == NULL || e->object_id == NULL || e->name == NULL ||
        e->device_id == NULL || e->device_name == NULL) {
        return 0;
    }

    /* Escaped copies of the free-form strings. */
    char esc_name[HA_DISCOVERY_MAX_LEN / 4];
    char esc_obj[HA_DISCOVERY_MAX_LEN / 4];
    char esc_dev_id[HA_DISCOVERY_MAX_LEN / 4];
    char esc_dev_name[HA_DISCOVERY_MAX_LEN / 4];
    if (!json_escape(e->name, esc_name, sizeof(esc_name)) ||
        !json_escape(e->object_id, esc_obj, sizeof(esc_obj)) ||
        !json_escape(e->device_id, esc_dev_id, sizeof(esc_dev_id)) ||
        !json_escape(e->device_name, esc_dev_name, sizeof(esc_dev_name))) {
        return 0;
    }

    char buf[HA_DISCOVERY_MAX_LEN];
    size_t len = 0;
    bool ok = true;

    ok &= append(buf, sizeof(buf), &len, "{\"~\":\"%s\",", e->base_topic);
    ok &= append(buf, sizeof(buf), &len, "\"name\":\"%s\",", esc_name);

    if (strcmp(e->component, "number") == 0) {
        if (e->attr == NULL || e->min_val > e->max_val) {
            return 0;
        }
        ok &= append(buf, sizeof(buf), &len,
                     "\"cmd_t\":\"~/cmd\",\"stat_t\":\"~/state/%s\",", e->attr);
        /* State payloads are bare numbers; no template needed. */
        ok &= append(buf, sizeof(buf), &len,
                     "\"min\":%d,\"max\":%d,\"step\":1,", e->min_val, e->max_val);
    } else if (strcmp(e->component, "button") == 0) {
        /* Command payload: the object id doubles as the bed command name. */
        char payload[128];
        if (e->timeout_ms > 0) {
            snprintf(payload, sizeof(payload),
                     "{\"cmd\":\"%s\",\"timeout_ms\":%u}", e->object_id,
                     e->timeout_ms);
        } else {
            snprintf(payload, sizeof(payload), "{\"cmd\":\"%s\"}", e->object_id);
        }
        char esc_payload[sizeof(payload) * 2];
        if (!json_escape(payload, esc_payload, sizeof(esc_payload))) {
            return 0;
        }
        ok &= append(buf, sizeof(buf), &len, "\"cmd_t\":\"~/cmd\",");
        ok &= append(buf, sizeof(buf), &len, "\"pl_cmd\":\"%s\",", esc_payload);
    } else if (strcmp(e->component, "select") == 0) {
        /* `options_json` is a pre-built JSON array literal, e.g. ["65","66"];
         * each option string is sent back as the decimal "value" in the cmd
         * payload via pl_tpl. */
        if (e->options_json == NULL || e->options_json[0] != '[') {
            return 0;
        }
        char tpl[160];
        snprintf(tpl, sizeof(tpl),
                 "{\"cmd\":\"%s\",\"value\":{{ value }}}", e->object_id);
        char esc_tpl[sizeof(tpl) * 2];
        if (!json_escape(tpl, esc_tpl, sizeof(esc_tpl))) {
            return 0;
        }
        ok &= append(buf, sizeof(buf), &len, "\"cmd_t\":\"~/cmd\",");
        ok &= append(buf, sizeof(buf), &len, "\"options\":%s,", e->options_json);
        ok &= append(buf, sizeof(buf), &len, "\"pl_tpl\":\"%s\",", esc_tpl);
    } else if (strcmp(e->component, "binary_sensor") == 0) {
        /* Availability: retained online/offline on the availability topic. */
        ok &= append(buf, sizeof(buf), &len,
                     "\"stat_t\":\"~/availability\","
                     "\"dev_cls\":\"connectivity\","
                     "\"pl_on\":\"online\",\"pl_off\":\"offline\",");
    } else {
        return 0; /* unsupported component */
    }

    /* One HA device groups every entity of this bed together: the device id
     * is shared while each entity gets a unique object id. */
    ok &= append(buf, sizeof(buf), &len,
                 "\"dev\":{\"ids\":[\"%s\"],\"names\":[\"%s\"],"
                 "\"mf\":\"Reverie\",\"mdl\":\"MotionSIGNATURE\"},",
                 esc_dev_id, esc_dev_name);
    ok &= append(buf, sizeof(buf), &len, "\"uniq_id\":\"%s_%s\"}", esc_dev_id,
                 esc_obj);

    if (!ok || len + 1 > out_size) {
        return 0;
    }
    memcpy(out, buf, len + 1);
    return len;
}