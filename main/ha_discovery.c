#include "ha_discovery.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "util.h"

/* fmt_or_fail: see util.h. Internal buffers are sized for the validated input
 * limits; truncation fails loudly instead of emitting a truncated config. */
#define fmt_or_fail(buf, size, ...) bedrest_fmt_or_fail(buf, size, __VA_ARGS__)

/** Build one discovery config document with cJSON so every free-form string
 *  (name, object id, device fields) is escaped by the library. `out` receives
 *  the serialized JSON; returns bytes written or 0 on invalid input / small
 *  buffer. */
size_t ha_discovery_config(char *out, size_t out_size,
                           const ha_discovery_entity_t *e) {
    if (out == NULL || out_size == 0 || e == NULL || e->base_topic == NULL ||
        e->component == NULL || e->object_id == NULL || e->name == NULL ||
        e->device_id == NULL || e->device_name == NULL) {
        return 0;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return 0;
    }
    bool ok = cJSON_AddStringToObject(root, "~", e->base_topic) != NULL &&
              cJSON_AddStringToObject(root, "name", e->name) != NULL;

    if (ok && strcmp(e->component, "number") == 0) {
        if (e->attr == NULL || e->min_val > e->max_val) {
            ok = false;
        } else {
            /* Without a command template HA publishes the bare slider value
             * ("46"), which the firmware rejects. Emit a cmd_tpl that wraps
             * it: {"cmd":"<object_id>","value":{{ value }}} — object ids for
             * number entities are exactly the bed's parameterized command
             * names (headposition, footposition, headmassage, footmassage,
             * lightbrightness, lighttimer). */
            char tpl[160];
            char stat_t[64];
            const char *cmd_name = e->cmd_name != NULL ? e->cmd_name
                                                        : e->object_id;
            ok = fmt_or_fail(tpl, sizeof(tpl),
                             "{\"cmd\":\"%s\",\"value\":{{ value }}}",
                             cmd_name) &&
                 fmt_or_fail(stat_t, sizeof(stat_t), "~/state/%s", e->attr);
            ok = ok && cJSON_AddStringToObject(root, "cmd_t", "~/cmd") &&
                 cJSON_AddStringToObject(root, "cmd_tpl", tpl) &&
                 cJSON_AddStringToObject(root, "stat_t", stat_t) &&
                 cJSON_AddNumberToObject(root, "min", e->min_val) &&
                 cJSON_AddNumberToObject(root, "max", e->max_val) &&
                 cJSON_AddNumberToObject(root, "step", 1);
        }
    } else if (ok && strcmp(e->component, "button") == 0) {
        /* Command payload: the object id doubles as the bed command name.
         * Built with cJSON so it can never contain unescaped quotes. */
        /* The button platform's payload key is payload_press (abbrev
         * pl_prs); an unknown key like pl_cmd is dropped and HA falls back
         * to its default "PRESS" payload, which the firmware rejects. */
        cJSON *payload = cJSON_CreateObject();
        ok = payload != NULL;
        if (ok) {
            ok = cJSON_AddStringToObject(payload, "cmd", e->object_id);
            if (e->timeout_ms > 0) {
                ok = cJSON_AddNumberToObject(payload, "timeout_ms", e->timeout_ms);
            }
        }
        char *payload_str = ok ? cJSON_PrintUnformatted(payload) : NULL;
        if (payload_str != NULL) {
            ok = cJSON_AddStringToObject(root, "cmd_t", "~/cmd") &&
                 cJSON_AddStringToObject(root, "pl_prs", payload_str);
            free(payload_str);
        } else {
            ok = false;
        }
        cJSON_Delete(payload);
    } else if (ok && strcmp(e->component, "select") == 0) {
        /* `options_json` is a JSON array literal, e.g. ["65","66"]; parse it
         * rather than splicing raw text into the document. Each option string
         * is sent back as the decimal "value" in the cmd payload via pl_tpl. */
        cJSON *options =
            cJSON_Parse(e->options_json != NULL ? e->options_json : "");
        if (options == NULL || !cJSON_IsArray(options)) {
            if (options != NULL) {
                cJSON_Delete(options);
            }
            ok = false;
        } else {
            char tpl[160];
            const char *cmd_name = e->cmd_name != NULL ? e->cmd_name
                                                        : e->object_id;
            ok = fmt_or_fail(tpl, sizeof(tpl),
                             "{\"cmd\":\"%s\",\"value\":{{ value }}}",
                             cmd_name);
            /* The template contains HA {{ value }} placeholders inside a
             * JSON string; cJSON escapes the braces harmlessly (they are not
             * special in JSON) and HA unescapes them back. Key must be
             * cmd_tpl (command_template): pl_tpl is not an HA abbreviation,
             * so it was dropped and HA sent bare option strings. */
            bool cmd_t_ok = cJSON_AddStringToObject(root, "cmd_t", "~/cmd") != NULL;
            bool tpl_ok = cJSON_AddStringToObject(root, "cmd_tpl", tpl) != NULL;
            if (cmd_t_ok && tpl_ok) {
                /* Hand ownership to root only once everything else is in
                 * place: a failure before this point would otherwise leave
                 * `options` attached to nothing and leak it. */
                ok = cJSON_AddItemToObject(root, "options", options);
            } else {
                cJSON_Delete(options);
                ok = false;
            }
        }
    } else if (ok && strcmp(e->component, "text_sensor") == 0) {
        /* Verbatim state topic; the firmware publishes plain strings.
         * `attr` names the state attribute (firmware_version, ...). */
        if (e->attr == NULL) {
            ok = false;
        } else {
            char stat_t[64];
            ok = fmt_or_fail(stat_t, sizeof(stat_t), "~/state/%s", e->attr);
            ok = ok && cJSON_AddStringToObject(root, "stat_t", stat_t);
        }
    } else if (ok && strcmp(e->component, "binary_sensor") == 0) {
        /* Availability: retained online/offline on the availability topic. */
        ok = cJSON_AddStringToObject(root, "stat_t", "~/availability") &&
             cJSON_AddStringToObject(root, "dev_cls", "connectivity") &&
             cJSON_AddStringToObject(root, "pl_on", "online") &&
             cJSON_AddStringToObject(root, "pl_off", "offline");
    } else {
        ok = false; /* unsupported component */
    }

    if (ok) {
        /* One HA device groups every entity of this bed together: the device
         * id is shared while each entity gets a unique object id.
         *
         * Device keys use the long-form schema. The old short form's plural
         * "names" was never in HA's DEVICE_ABBREVIATIONS (singular "name"
         * abbreviates to itself), so HA rejected every config with
         * "not a valid option ... at 'device.names'" and no entities were
         * created. Long-form keys are the stable contract going forward. */
        cJSON *dev = cJSON_AddObjectToObject(root, "device");
        if (dev == NULL) {
            ok = false;
        } else {
            cJSON *ids = cJSON_CreateArray();
            ok = ids != NULL &&
                 cJSON_AddItemToArray(ids, cJSON_CreateString(e->device_id)) &&
                 cJSON_AddItemToObject(dev, "identifiers", ids) &&
                 cJSON_AddStringToObject(dev, "name", e->device_name) &&
                 cJSON_AddStringToObject(dev, "manufacturer", "Reverie") &&
                 cJSON_AddStringToObject(dev, "model", "MotionSIGNATURE");
        }
        char uniq[96];
        ok = ok && fmt_or_fail(uniq, sizeof(uniq), "%s_%s", e->device_id,
                               e->object_id) &&
             cJSON_AddStringToObject(root, "uniq_id", uniq);
    }

    size_t result = 0;
    if (ok) {
        char *json = cJSON_PrintUnformatted(root);
        if (json != NULL) {
            size_t n = strlen(json);
            if (n + 1 <= out_size) {
                memcpy(out, json, n + 1);
                result = n;
            }
            free(json);
        }
    }
    cJSON_Delete(root);
    return result;
}