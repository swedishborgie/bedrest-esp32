/**
 * OTA updates from public GitHub releases.
 *
 * Flow: query the GitHub releases API for the latest tag, compare against the
 * build-stamped version (pure comparison below, host-unit-testable), then
 * stream the release's `bedrest-esp32.bin` asset through esp_https_ota into
 * the idle OTA slot. The base URL is fixed in NVS; callers can trigger
 * check/install but cannot redirect the device at arbitrary URLs. TLS uses
 * the ESP-IDF certificate bundle, so public CAs validate api.github.com and
 * objects.githubusercontent.com with no embedded certificates.
 */
#include "ota_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include "ota_update_version.h"

static const char *TAG = "ota";

/* GitHub rejects API requests without a User-Agent header (403), so send an
 * identifying one on every request, including redirect hops. */
#define OTA_USER_AGENT "bedrest-esp32-ota/1.0"

/* Mirror the config_store.h limit: BEDREST_OTA_URL_BASE_MAX_LEN is 159,
 * NUL-exclusive, so this buffer (which holds the value plus NUL) is one byte
 * larger. This component deliberately does not depend on main/, so the number
 * is duplicated here; keep them in sync by hand if the config limit changes. */
#define OTA_BASE_URL_MAX 160 /* == BEDREST_OTA_URL_BASE_MAX_LEN (159) + 1 */
/* Longest release tag we accept. Sized to the version-string constant in
 * ota_update_version.h: longer tags are rejected rather than truncated, so a
 * clipped tag can never be mistaken for a valid version. */
#define OTA_TAG_MAX_LEN BEDREST_VERSION_STR_MAX_LEN

/* URL buffers: base + the longest path suffix we build. Derived from the
 * literals so a suffix change can't silently outgrow the buffer. */
/* ota_url_base may be either form:
 *   - full repo root: https://github.com/OWNER/REPO (the factory default), or
 *   - server root only: https://github.com, in which case the owner/repo
 *     path is appended for downloads below.
 * The version check queries the GitHub REST API on api.github.com (the web
 * route <root>/<repo>/releases/latest returns HTML, not JSON); release
 * downloads use the web route, which 302s to objects.githubusercontent.com —
 * both hosts are inside the cert bundle's trust domain. */
#define OTA_OWNER_REPO "swedishborgie/bedrest-esp32"
#define OTA_API_HOST "https://api.github.com"
#define OTA_API_REPO_PATH "/repos/" OTA_OWNER_REPO
#define OTA_WEB_REPO_PATH "/" OTA_OWNER_REPO
#define OTA_URL_LATEST_SUFFIX "/releases/latest"
#define OTA_URL_DOWNLOAD_PREFIX "/releases/download/"
#define OTA_ASSET_NAME "bedrest-esp32.bin"
#define OTA_URL_BUF_LEN \
    (OTA_BASE_URL_MAX + sizeof(OTA_WEB_REPO_PATH) - 1 + \
     sizeof(OTA_URL_LATEST_SUFFIX) + sizeof(OTA_URL_DOWNLOAD_PREFIX) - 1 + \
     OTA_TAG_MAX_LEN + sizeof("/") + sizeof(OTA_ASSET_NAME))
/* The releases/latest JSON carries the full release payload (body, assets,
 * author metadata), which routinely exceeds 8 KB and has been observed at
 * ~12 KB. 16 KB leaves generous headroom; this is heap-allocated on the MQTT
 * event task, not stack. */
#define OTA_API_BUF_SIZE 16384

static char s_base_url[OTA_BASE_URL_MAX];

esp_err_t bedrest_ota_init(const char *base_url) {
    memset(s_base_url, 0, sizeof(s_base_url));
    if (base_url != NULL) {
        strlcpy(s_base_url, base_url, sizeof(s_base_url));
        /* Trim a trailing slash so URL construction below is uniform. */
        size_t n = strlen(s_base_url);
        while (n > 0 && s_base_url[n - 1] == '/') {
            s_base_url[--n] = '\0';
        }
    }
    ESP_LOGI(TAG, "OTA init: base='%s'",
             s_base_url[0] ? s_base_url : "(unset)");
    return ESP_OK;
}

bool bedrest_ota_enabled(void) {
    return s_base_url[0] != '\0';
}

const char *bedrest_ota_current_version(void) {
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc == NULL || desc->version[0] == '\0') {
        /* Should never happen on a real image, but version comparison must
         * not dereference NULL; an empty string sorts as "oldest" and simply
         * means no update is offered. */
        static const char unknown[] = "0.0.0";
        return unknown;
    }
    return desc->version;
}

/* ---- GitHub API interaction ---- */

/** True if the configured base already ends with OWNER/REPO (the factory
 *  default form, e.g. https://github.com/swedishborgie/bedrest-esp32).
 *  Trailing slashes were trimmed at init. */
static bool ota_base_has_repo_path(void) {
    static const char REPO_SUFFIX[] = OTA_OWNER_REPO;
    size_t base_len = strlen(s_base_url);
    size_t suffix_len = sizeof(REPO_SUFFIX) - 1;
    return base_len >= suffix_len &&
           memcmp(s_base_url + base_len - suffix_len, REPO_SUFFIX,
                  suffix_len) == 0;
}

/** Build the version-check URL on the GitHub API host into buf.
 *  Returns false on truncation. The check always goes to api.github.com —
 *  the configured base only selects which repository is queried (baked in),
 *  and its host part is irrelevant for the JSON API. */
static bool ota_api_url(char *buf, size_t size) {
    int n = snprintf(buf, size, "%s%s%s", OTA_API_HOST,
                     OTA_API_REPO_PATH, OTA_URL_LATEST_SUFFIX);
    return n > 0 && (size_t)n < size;
}

/** Build a download/release URL on the configured base into buf; returns
 *  false on truncation. The web repo path is appended only when the base
 *  doesn't already carry it (server-root form). */
static bool ota_base_url(char *buf, size_t size, const char *suffix) {
    bool has_repo = ota_base_has_repo_path();
    int n = snprintf(buf, size, "%s%s%s", s_base_url,
                     has_repo ? "" : OTA_WEB_REPO_PATH, suffix);
    return n > 0 && (size_t)n < size;
}

/** Fetch a URL into buf (NUL-terminated). Returns ESP_OK with the body on
 *  HTTP 200; otherwise ESP_FAIL (status/transport errors logged). */
static esp_err_t ota_http_get(char *buf, size_t buf_size, const char *url) {
    esp_http_client_config_t cfg = {0};
    cfg.url = url;
    /* Validate against the standard CA bundle: api.github.com and the
     * download CDN's certificate chain are both covered, so nothing needs
     * pinning or embedding. */
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = OTA_USER_AGENT;
    /* Bundle-free TLS handshakes are fast, but keep headroom for DNS and
     * slow links; the old 15 s default timed out mid-handshake in testing. */
    cfg.timeout_ms = 30000;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    int hdr_ret = esp_http_client_fetch_headers(client);
    /* fetch_headers returns the body length on success or a negative
     * esp_err_t on failure; the HTTP status comes from get_status_code(). */
    if (hdr_ret < 0) {
        ESP_LOGW(TAG, "GET %s -> fetch failed: %s", url,
                 esp_err_to_name(hdr_ret));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    /* Redirect handling: open()/fetch_headers() do NOT follow redirects by
     * themselves — only esp_http_client_perform() loops. GitHub's release-
     * asset URLs 302 to the download CDN, so drive the state machine and
     * stop at the first non-redirect response. */
    int status;
    char drain[64];
    for (int redirects = 0;; redirects++) {
        /* Record this response's status before anything clears it. */
        status = esp_http_client_get_status_code(client);
        if (status < 300 || status >= 400) {
            break; /* final response: accept or report below */
        }
        if (redirects >= 5) {
            ESP_LOGW(TAG, "GET %s -> too many redirects", url);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        /* Drain whatever body belongs to this response so the parser is in
         * a defined state before the next request. */
        while (esp_http_client_read(client, drain, sizeof(drain)) > 0) {
        }
        esp_http_client_close(client);
        if (esp_http_client_set_redirection(client) != ESP_OK) {
            ESP_LOGW(TAG, "GET %s -> redirect without Location", url);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        if (esp_http_client_open(client, 0) != ESP_OK) {
            ESP_LOGW(TAG, "GET %s -> redirect open failed", url);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        hdr_ret = esp_http_client_fetch_headers(client);
        if (hdr_ret < 0) {
            ESP_LOGW(TAG, "GET %s -> fetch failed: %s", url,
                     esp_err_to_name(hdr_ret));
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
    }
    if (status != 200) {
        ESP_LOGW(TAG, "GET %s -> HTTP %d", url, status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    int n = esp_http_client_read_response(client, buf, (int)buf_size - 1);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (n <= 0) {
        return ESP_FAIL;
    }
    /* read_response stops at the cap without NUL-terminating, so a body of
     * exactly buf_size - 1 bytes is indistinguishable from a truncated one.
     * Fail closed rather than parse a document we can't prove is complete. */
    if (n >= (int)buf_size - 1) {
        ESP_LOGW(TAG, "Response exceeded %d bytes; refusing to parse", n);
        return ESP_FAIL;
    }
    buf[n] = '\0';
    return ESP_OK;
}

/** Extract the release tag from a GitHub /releases/latest JSON document.
 *  Returns true and fills `out` on success. */
static bool ota_parse_latest_tag(const char *json, char *out, size_t out_size) {
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return false;
    }
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
    bool ok = cJSON_IsString(tag) && tag->valuestring[0] != '\0' &&
              strlen(tag->valuestring) < out_size;
    if (ok) {
        /* strlcpy takes a non-const dest but also reads src; the source is
         * const here, so copy explicitly rather than casting away const.
         * The length was just validated against out_size, and the NUL below
         * lands at index strlen < out_size. */
        size_t len = strlen(tag->valuestring);
        memcpy(out, tag->valuestring, len);
        out[len] = '\0';
    }
    cJSON_Delete(root);
    return ok;
}

bedrest_ota_check_result_t bedrest_ota_check(char *latest, size_t out_size) {
    if (!bedrest_ota_enabled()) {
        return BEDREST_OTA_UPDATE_ERROR;
    }
    char url[OTA_URL_BUF_LEN];
    if (!ota_api_url(url, sizeof(url))) {
        return BEDREST_OTA_UPDATE_ERROR;
    }
    /* Heap, not stack: this runs on the MQTT event task whose default stack
     * is a few KB (a 4 KB body buffer overflowed it on hardware). */
    char *body = malloc(OTA_API_BUF_SIZE);
    if (body == NULL) {
        return BEDREST_OTA_UPDATE_ERROR;
    }
    if (ota_http_get(body, OTA_API_BUF_SIZE, url) != ESP_OK) {
        free(body);
        return BEDREST_OTA_UPDATE_ERROR;
    }
    char tag[OTA_TAG_MAX_LEN];
    if (!ota_parse_latest_tag(body, tag, sizeof(tag))) {
        ESP_LOGW(TAG, "Could not parse tag_name from releases API response");
        free(body);
        return BEDREST_OTA_UPDATE_ERROR;
    }
    free(body);
    strlcpy(latest, tag, out_size);
    int cmp = bedrest_ota_compare_versions(
        bedrest_ota_current_version(), latest);
    ESP_LOGI(TAG, "current=%s latest=%s (%s)",
             bedrest_ota_current_version(), latest,
             cmp < 0 ? "update available"
                     : (cmp > 0 ? "ahead of release" : "up to date"));
    return cmp < 0 ? BEDREST_OTA_UPDATE_AVAILABLE : BEDREST_OTA_UPDATE_NONE;
}

esp_err_t bedrest_ota_install(void (*on_progress)(size_t, size_t, void *),
                              void *ctx) {
    if (!bedrest_ota_enabled()) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Resolve the latest release tag first (GitHub API) so we download
     * exactly one asset. */
    char url[OTA_URL_BUF_LEN];
    if (!ota_api_url(url, sizeof(url))) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* Heap for the same reason as in bedrest_ota_check(): install can run
     * on a task with a modest stack. */
    char *body = malloc(OTA_API_BUF_SIZE);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (ota_http_get(body, OTA_API_BUF_SIZE, url) != ESP_OK) {
        free(body);
        return ESP_FAIL;
    }
    char tag[OTA_TAG_MAX_LEN];
    if (!ota_parse_latest_tag(body, tag, sizeof(tag))) {
        free(body);
        return ESP_FAIL;
    }
    free(body);

    /* Download URL on the configured base: <base>[repo path]<download
     * prefix><tag>/<asset> — the same asset name CI attaches in
     * scripts/create-release.sh. GitHub 302s this to the download CDN. */
    if (!ota_base_url(url, sizeof(url), OTA_URL_DOWNLOAD_PREFIX)) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t used = strlen(url);
    int n = snprintf(url + used, sizeof(url) - used, "%s/%s", tag,
                     OTA_ASSET_NAME);
    if (n <= 0 || (size_t)n >= sizeof(url) - used) {
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "Installing firmware from %s", url);

    esp_http_client_config_t http_cfg = {0};
    http_cfg.url = url;
    http_cfg.timeout_ms = 60000;
    /* Same CA bundle as the API query (see ota_http_get): the download URL
     * redirects to objects.githubusercontent.com, also covered. */
    http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    http_cfg.user_agent = OTA_USER_AGENT;
    http_cfg.max_redirection_count = 5;
    /* The default HTTP buffers are 512 bytes (DEFAULT_HTTP_BUF_SIZE). The
     * TX buffer holds the request line (method + full URL path), which overflows
     * when GitHub redirects to a long CDN URL — observed as "HTTP_CLIENT:
     * Out of buffer" in http_client_prepare_first_line. The RX buffer streams
     * the ~1.3 MB image body. 4 KB each is comfortably within heap budget. */
    http_cfg.buffer_size = 4096;
    http_cfg.buffer_size_tx = 4096;

    esp_https_ota_config_t ota_cfg = {0};
    ota_cfg.http_config = &http_cfg;

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        return err;
    }

    int total = esp_https_ota_get_image_size(handle);
    while (true) {
        err = esp_https_ota_perform(handle);
        if (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            if (on_progress != NULL && total > 0) {
                on_progress((size_t)esp_https_ota_get_image_len_read(handle),
                            (size_t)total, ctx);
            }
            continue;
        }
        break;
    }
    esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "OTA image written and validated; reboot to activate");
    return ESP_OK;
}
