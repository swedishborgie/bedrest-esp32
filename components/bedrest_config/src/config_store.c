#include "bedrest_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"


static const char *TAG = "config";

#define NVS_NS "bedrest"

static esp_err_t get_str(nvs_handle_t h, const char *key, char *dst, size_t len) {
    size_t required = len;
    esp_err_t err = nvs_get_str(h, key, dst, &required);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        dst[0] = '\0';
        return ESP_OK; /* treat missing as empty */
    }
    return err;
}

/** Like get_str but reports whether the key was actually present, so callers
 *  can tell "never stored" (use a factory default) from "stored empty"
 *  (an explicit choice, e.g. OTA deliberately disabled). */
static esp_err_t get_str_ex(nvs_handle_t h, const char *key, char *dst,
                            size_t len, bool *present) {
    esp_err_t err = get_str(h, key, dst, len);
    *present = (err == ESP_OK);
    return err;
}
    if (err != ESP_OK) {
        /* Corrupt or oversized entry: leave dst empty so validation fails
         * loudly instead of using a partially-read value. */
        dst[0] = '\0';
        ESP_LOGE(TAG, "reading '%s' failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t put_str(nvs_handle_t h, const char *key, const char *val) {
    if (val == NULL || val[0] == '\0') {
        esp_err_t err = nvs_erase_key(h, key);
        /* Erasing a key that was never stored (fresh device, or optional
         * field left empty) is not an error — the desired end state is
         * "key absent", which already holds. Without this, the first save
         * with any empty optional field fails with ESP_ERR_NVS_NOT_FOUND
         * (0x1102 = 4354) and the portal can never provision. */
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            return ESP_OK;
        }
        return err;
    }
    return nvs_set_str(h, key, val);
}

esp_err_t bedrest_config_nvs_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

bool bedrest_config_load(bedrest_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));

    /* Factory fallbacks from Kconfig (may be empty strings). */
    strlcpy(cfg->mqtt_uri, CONFIG_BEDREST_MQTT_URI, sizeof(cfg->mqtt_uri));
    strlcpy(cfg->label, CONFIG_BEDREST_BED_LABEL, sizeof(cfg->label));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        /* Still validate the Kconfig fallback. */
        goto validate;
    }

    /* Read errors (corrupt/oversized NVS entries) are logged by get_str and
     * leave the field empty; validation below then fails closed and sends us
     * to the portal. Missing keys are treated as empty, not an error. */
    get_str(h, "ssid", cfg->ssid, sizeof(cfg->ssid));
    get_str(h, "pass", cfg->pass, sizeof(cfg->pass));
    get_str(h, "mqtt_uri", cfg->mqtt_uri, sizeof(cfg->mqtt_uri));
    get_str(h, "mqtt_user", cfg->mqtt_user, sizeof(cfg->mqtt_user));
    get_str(h, "mqtt_pass", cfg->mqtt_pass, sizeof(cfg->mqtt_pass));
    get_str(h, "bed_mac", cfg->bed_mac, sizeof(cfg->bed_mac));
    get_str(h, "label", cfg->label, sizeof(cfg->label));
    /* OTA base URL: apply the Kconfig factory default (this project's GitHub
     * repo) whenever the key was never stored, so a fresh device has updates
     * on out of the box and a blank portal field means "use the default".
     * put_str() erases empty values, so an explicitly-blank save also lands
     * here as "absent" and re-applies the default — that is intentional for a
     * public release where OTA-from-GitHub is the expected baseline. */
    bool ota_present = false;
    get_str_ex(h, "ota_url_base", cfg->ota_url_base,
               sizeof(cfg->ota_url_base), &ota_present);
    if (!ota_present) {
        strlcpy(cfg->ota_url_base, CONFIG_BEDREST_OTA_URL_BASE,
                sizeof(cfg->ota_url_base));
    }
    nvs_close(h);

validate:
    if (cfg->ssid[0] == '\0') {
        return false;
    }
    /* Values beyond BEDREST_SSID_MAX_LEN / BEDREST_PASS_MAX_LEN would be
     * silently truncated by strlcpy when we hand them to esp_wifi_set_config
     * (wrong AP or confusing failure). Fail closed and send the user back to
     * the portal instead. */
    if (strlen(cfg->ssid) > BEDREST_SSID_MAX_LEN ||
        strlen(cfg->pass) > BEDREST_PASS_MAX_LEN) {
        ESP_LOGW(TAG, "Stored WiFi credentials exceed driver limits; "
                 "re-provisioning required");
        return false;
    }
    if (cfg->mqtt_uri[0] == '\0') {
        return false;
    }
    if (!bedrest_config_label_valid(cfg->label)) {
        ESP_LOGW(TAG, "Invalid label stored in NVS; re-provisioning required");
        return false;
    }
    uint8_t mac[BEDREST_MAC_BYTES];
    if (!bedrest_config_mac_bytes(cfg, mac)) {
        return false;
    }
    return true;
}

esp_err_t bedrest_config_save(const bedrest_config_t *cfg) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = put_str(h, "ssid", cfg->ssid);
    if (err == ESP_OK) err = put_str(h, "pass", cfg->pass);
    if (err == ESP_OK) err = put_str(h, "mqtt_uri", cfg->mqtt_uri);
    if (err == ESP_OK) err = put_str(h, "mqtt_user", cfg->mqtt_user);
    if (err == ESP_OK) err = put_str(h, "mqtt_pass", cfg->mqtt_pass);
    if (err == ESP_OK) err = put_str(h, "bed_mac", cfg->bed_mac);
    if (err == ESP_OK) err = put_str(h, "label", cfg->label);
    if (err == ESP_OK) err = put_str(h, "ota_url_base", cfg->ota_url_base);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t bedrest_config_erase(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

bool bedrest_config_label_valid(const char *s) {
    if (s == NULL) {
        return false;
    }
    size_t len = strlen(s);
    if (len == 0 || len > BEDREST_LABEL_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* Format string stays in lockstep with BEDREST_MAC_BYTES: each "%hhx:"
 * group is exactly 5 chars except the final "%hhx" (4), so the literal's
 * length pins both the number of conversions and that none were dropped. */
#define MAC_SCAN_FMT "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx"
_Static_assert(sizeof(MAC_SCAN_FMT) - 1 == BEDREST_MAC_BYTES * 5 - 1,
               "MAC_SCAN_FMT must have one %hhx per MAC byte");

bool bedrest_config_mac_bytes(const bedrest_config_t *cfg, uint8_t mac[BEDREST_MAC_BYTES]) {
    if (sscanf(cfg->bed_mac, MAC_SCAN_FMT,
               &mac[0], &mac[1], &mac[2], &mac[3], &mac[4],
               &mac[BEDREST_MAC_BYTES - 1]) != BEDREST_MAC_BYTES) {
        return false;
    }
    /* Reject trailing garbage ("AA:...:FF:11" etc.): only whitespace may
     * follow the last byte. One ':' separator per byte pair. */
    const char *rest = cfg->bed_mac + strspn(cfg->bed_mac, " \t");
    for (size_t i = 0; i < BEDREST_MAC_BYTES - 1; i++) {
        rest = strchr(rest, ':');
        if (rest == NULL) {
            return false;
        }
        rest++;
    }
    rest += strspn(rest, "0123456789abcdefABCDEF");
    rest += strspn(rest, " \t");
    if (*rest != '\0') {
        return false;
    }
    return true;
}
