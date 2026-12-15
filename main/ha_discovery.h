/**
 * Home Assistant MQTT discovery configuration generation.
 *
 * Emits retained `homeassistant/<component>/...` config messages so the bed
 * auto-registers in Home Assistant as a single device with:
 *   - number entities for positions/massage levels (sliders)
 *   - buttons for one-shot commands (presets, flat, zero-g, motion jog, ...)
 *   - selects for preset-style parameterized commands
 *   - a connectivity binary_sensor driven by the availability topic
 *
 * All topics are derived from the entity's `base_topic` (`bedrest/<label>`)
 * using HA's `~` base-topic substitution:
 *   - number:        command `<base>/cmd`, state `<base>/state/<attr>`
 *                    (bare numeric payload, no template needed)
 *   - button:        command `<base>/cmd`, payload {"cmd":"<object_id>"}
 *                    (+ "timeout_ms":N when timeout_ms > 0)
 *   - select:        command `<base>/cmd`; options are JSON strings that get
 *                    sent back as {"cmd":"<object_id>","value":<option>} via
 *                    pl_tpl. No state topic (the bed doesn't report presets).
 *   - binary_sensor: state `<base>/availability`, online/offline payloads.
 *   - text_sensor:   state `<base>/state/<text_attr>`, verbatim payload
 *                    (used for firmware version / OTA progress).
 *
 * Uses cJSON for document building/escaping. On the device this is IDF's
 * `json` component; host unit tests link a vendored copy of the same cJSON
 * (test/vendor/cjson) so no ESP-IDF is needed to run them.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Largest single discovery config payload we generate. */
#define HA_DISCOVERY_MAX_LEN 640

/** One entity's discovery configuration input. */
typedef struct {
    const char *base_topic;   /**< bedrest/<label>; topics are ~-relative. */
    const char *component;    /**< "number", "button", "select", "binary_sensor",
                                 "text_sensor". */
    const char *object_id;    /**< unique within the device (snake_case). */
    const char *name;         /**< friendly name shown in HA. */
    const char *attr;         /**< number: state attribute name (head_pos, ...). */
    const char *cmd_name;     /**< number/select: wire command name when it
                                 differs from object_id (e.g. head_position
                                 -> "headposition"). NULL = use object_id. */
    int min_val;              /**< number: minimum value. */
    int max_val;              /**< number: maximum value. */
    unsigned timeout_ms;      /**< button: optional momentary timeout in payload. */
    const char *options_json; /**< select: JSON array literal, e.g. ["65","66"]. */
    const char *device_id;    /**< shared HA device id for all bed entities. */
    const char *device_name;  /**< shared HA device friendly name. */
} ha_discovery_entity_t;

/**
 * Render one discovery config message (JSON, NUL-terminated) into `out`.
 * Returns bytes written (excluding NUL), or 0 on invalid args / small buffer.
 */
size_t ha_discovery_config(char *out, size_t out_size,
                           const ha_discovery_entity_t *entity);

#ifdef __cplusplus
}
#endif