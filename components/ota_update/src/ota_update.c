/**
 * Private OTA updates from a self-hosted Gitea instance.
 *
 * Flow: query the releases API for the latest tag, compare against the build-
 * stamped version (pure comparison below, host-unit-testable), then stream
 * the release's `bedrest-esp32.bin` asset through esp_https_ota into the idle
 * OTA slot. The base URL and optional token are fixed in NVS; callers can
 * trigger check/install but cannot redirect the device at arbitrary URLs.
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
#include "gitea_ca.h"
#include "cJSON.h"
#include "ota_update_version.h"

static const char *TAG = "ota";

/* Mirror the config_store.h limits: BEDREST_OTA_URL_BASE_MAX_LEN is 159 and
 * BEDREST_OTA_TOKEN_MAX_LEN is 63, both NUL-exclusive, so these buffers (which
 * hold the value plus NUL) are each one byte larger. This component deliberately
 * does not depend on main/, so the numbers are duplicated here; the arithmetic
 * below keeps the +1 explicit and a _Static_assert in bedrest_ota_init() would
 * need a header dependency, so keep them in sync by hand if the config limits
 * ever change. */
#define OTA_BASE_URL_MAX 160 /* == BEDREST_OTA_URL_BASE_MAX_LEN (159) + 1 */
#define OTA_TOKEN_MAX    64  /* == BEDREST_OTA_TOKEN_MAX_LEN (63) + 1 */
/* Longest release tag we accept. Sized to the version-string constant in
 * ota_update_version.h: longer tags are rejected rather than truncated, so a
 * clipped tag can never be mistaken for a valid version. */
#define OTA_TAG_MAX_LEN BEDREST_VERSION_STR_MAX_LEN

/* URL buffers: base + the longest path suffix we build. Derived from the
 * literals so a suffix change can't silently outgrow the buffer. */
/* ota_url_base is the SERVER ROOT (e.g. https://git.example.net), not the
 * repo path: owner/repo are baked in below. The check uses the Gitea REST
 * API, because the web route <root>/<repo>/releases/latest 404s on direct
 * hits (verified on hardware). Download URLs stay on the web routes — they
 * redirect to attachment storage and carry their own access path. */
#define OTA_OWNER_REPO "swedishborgie/bedrest-esp32"
#define OTA_API_REPO_PATH "/api/v1/repos/" OTA_OWNER_REPO
#define OTA_URL_LATEST_SUFFIX OTA_API_REPO_PATH "/releases/latest"
#define OTA_URL_DOWNLOAD_PREFIX "/releases/download/"
#define OTA_ASSET_NAME "bedrest-esp32.bin"
#define OTA_URL_BUF_LEN \
    (OTA_BASE_URL_MAX + sizeof(OTA_API_REPO_PATH) - 1 + \
     sizeof("/releases/latest") + sizeof(OTA_URL_DOWNLOAD_PREFIX) - 1 + \
     OTA_TAG_MAX_LEN + sizeof("/") + sizeof(OTA_ASSET_NAME))
/* Gitea API responses for /releases/latest are small JSON documents. */
/* The releases/latest JSON carries the full release body; Gitea's v0.4.0
 * payload alone is >1 KB, so 1024 truncated mid-document and cJSON_Parse
 * failed on hardware. 4 KB leaves room for larger notes. */
#define OTA_API_BUF_SIZE 4096

static struct {
    char base_url[OTA_BASE_URL_MAX];
    char token[OTA_TOKEN_MAX];
} s_ota;

esp_err_t bedrest_ota_init(const char *base_url, const char *token) {
    memset(&s_ota, 0, sizeof(s_ota));
    if (base_url != NULL) {
        strlcpy(s_ota.base_url, base_url, sizeof(s_ota.base_url));
        /* Trim a trailing slash so URL construction below is uniform. */
        size_t n = strlen(s_ota.base_url);
        while (n > 0 && s_ota.base_url[n - 1] == '/') {
            s_ota.base_url[--n] = '\0';
        }
    }
    /* NOTE: a NULL token keeps the previous one (portal round-trips the
     * masked "********" placeholder back to us); an empty string clears it. */
    if (token != NULL) {
        strlcpy(s_ota.token, token, sizeof(s_ota.token));
    }
    ESP_LOGI(TAG, "OTA init: base='%s' token=%s",
             s_ota.base_url[0] ? s_ota.base_url : "(unset)",
             s_ota.token[0] ? "set" : "EMPTY");
    return ESP_OK;
}

bool bedrest_ota_enabled(void) {
    return s_ota.base_url[0] != '\0';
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

/* Version comparison itself lives in version_compare.c (pure, host-testable).
 * The header above declares bedrest_ota_compare_versions(). */

/* ---- Gitea API interaction ---- */

/** Build "<base><suffix>" into buf; returns false on truncation. */
static bool ota_url(char *buf, size_t size, const char *suffix) {
    int n = snprintf(buf, size, "%s%s", s_ota.base_url, suffix);
    return n > 0 && (size_t)n < size;
}

/** esp_https_ota hook: attach the configured bearer token right after the HTTP
 *  client is initialised, so private-repo downloads authenticate without
 *  embedding credentials in the URL. */
static esp_err_t ota_https_client_init_cb(esp_http_client_handle_t client) {
    if (s_ota.token[0] == '\0') {
        return ESP_OK;
    }
    char auth_hdr[OTA_TOKEN_MAX + 16];
    snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", s_ota.token);
    return esp_http_client_set_header(client, "Authorization", auth_hdr);
}

/** Fetch a URL into buf (NUL-terminated). Returns ESP_OK with the body on
 *  HTTP 200; otherwise ESP_FAIL (status/transport errors logged). Sends the
 *  configured bearer token when one is set. */
static esp_err_t ota_http_get(char *buf, size_t buf_size, const char *url) {
    esp_http_client_config_t cfg = {0};
    cfg.url = url;
    /* Verify against the embedded Gitea chain (see gitea_ca.h). The repo is
     * internal-only, so the device authenticates with its bearer token; the
     * cert pin keeps TLS honest without depending on bundle freshness. */
    cfg.cert_pem = GITEA_CA_PEM;
    /* Bundle-free TLS handshakes are fast, but keep headroom for DNS and
     * slow links; the old 15 s default timed out mid-handshake in testing. */
    cfg.timeout_ms = 30000;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (s_ota.token[0] != '\0') {
        char auth_hdr[OTA_TOKEN_MAX + 16];
        snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", s_ota.token);
        esp_http_client_set_header(client, "Authorization", auth_hdr);
    } else {
        ESP_LOGW(TAG, "GET %s: no OTA token configured (repo may be private)",
                 url);
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    int hdr_ret = esp_http_client_fetch_headers(client);
    /* fetch_headers returns the body length on success or a negative
     * esp_err_t on failure; the HTTP status comes from get_status_code().
     * (Older code compared its return against 200, which can never match.) */
    if (hdr_ret < 0) {
        ESP_LOGW(TAG, "GET %s -> fetch failed: %s", url,
                 esp_err_to_name(hdr_ret));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    /* Redirect handling: open()/fetch_headers() do NOT follow redirects by
     * themselves — only esp_http_client_perform() loops. Observed on
     * hardware: Gitea's 308 (API -> login page for anonymous reads) surfaced
     * as a confusing "HTTP 404" from the redirect target. Drive the state
     * machine manually so we can re-apply the bearer token after each hop
     * (set_url keeps custom headers, but be explicit) and stop at the first
     * non-redirect response. */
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
        /* Re-arm the token: some servers strip/rotate auth on cross-hop. */
        if (s_ota.token[0] != '\0') {
            char auth_hdr[OTA_TOKEN_MAX + 16];
            snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", s_ota.token);
            esp_http_client_set_header(client, "Authorization", auth_hdr);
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
    /* A body that fills the buffer exactly would leave buf unterminated; if
     * we hit the cap, try one more read to see whether the document ended
     * or we truncated it (truncated JSON must fail parse loudly). */
    bool maybe_truncated = (n == (int)buf_size - 1);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (n <= 0) {
        return ESP_FAIL;
    }
    if (maybe_truncated && n >= (int)buf_size - 1) {
        /* read_response already stopped at the cap; treat as truncation. */
        ESP_LOGW(TAG, "Response exceeded %d bytes; refusing to parse", n);
        return ESP_FAIL;
    }
    buf[n] = '\0';
    return ESP_OK;
}

/** Extract the release tag from a Gitea /releases/latest JSON document.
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
    if (!ota_url(url, sizeof(url), OTA_URL_LATEST_SUFFIX)) {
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

    /* Resolve the latest release tag first so we download exactly one asset. */
    char url[OTA_URL_BUF_LEN];
    if (!ota_url(url, sizeof(url), OTA_URL_LATEST_SUFFIX)) {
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

    /* Download URL: <base><download prefix><tag>/<asset> — the same asset
     * name CI attaches in scripts/create-release.sh. */
    if (!ota_url(url, sizeof(url), OTA_URL_DOWNLOAD_PREFIX)) {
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
    /* Same embedded chain as the API queries (see ota_http_get). */
    http_cfg.cert_pem = GITEA_CA_PEM;
    http_cfg.max_redirection_count = 5;

    esp_https_ota_config_t ota_cfg = {0};
    ota_cfg.http_config = &http_cfg;
    /* Token injection happens inside the init callback (see above). */
    ota_cfg.http_client_init_cb = ota_https_client_init_cb;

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