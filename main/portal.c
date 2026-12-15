#include "portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "cJSON.h"

#include "portal_dns.h"
#include "portal_page.h"
#include "util.h"

static const char *TAG = "portal";

/* WiFi scan bookkeeping. The SoftAP driver holds at most a few dozen BSS
 * entries; we ask for this many. If the initial scan is still running when
 * /scan arrives, we retry up to SCAN_RETRY_COUNT x SCAN_RETRY_DELAY_MS
 * (the WIFI_EVENT_SCAN_DONE event normally resolves it much sooner). */
#define SCAN_RESULTS_MAX 20
#define SCAN_RETRY_COUNT 5
#define SCAN_RETRY_DELAY_MS 200
/* Cap on SSIDs echoed back by /scan: bounds the JSON output even when every
 * neighbour SSID is maximal length. cJSON escapes each entry, so the printed
 * array stays well under the HTTP response limit. */
#define SCAN_LIST_MAX 16

/* Set when the user submits the form in captive-portal (AP-only) mode: the
 * portal task then tears down and reboots into normal mode. In always-on
 * mode nothing is set here; handle_save() calls main's apply callback
 * instead (bedrest_portal_notify_saved). */
static EventGroupHandle_t s_portal_done;
#define PORTAL_DONE_BIT BIT0

/* Set by bedrest_config_http_start(): the server runs on the live interface
 * and saves apply live without rebooting. */
static bool s_config_mode;

/** Callback installed by main to apply a freshly saved configuration live
 *  (STA reconnect / MQTT restart). NULL until main registers it. */
typedef void (*config_saved_fn_t)(void);
static config_saved_fn_t s_on_config_saved;

/* ---- WiFi scan state ----
 *
 * The scan kicked off in bedrest_portal_start() can still be running when
 * the browser asks /scan; esp_wifi_scan_get_ap_records() then fails with
 * ESP_ERR_WIFI_STATE ("scan in progress") rather than returning results,
 * which showed up as an empty SSID list. handle_scan() now waits on the
 * WIFI_EVENT_SCAN_DONE event (bounded by SCAN_POLL_COUNT x
 * SCAN_POLL_DELAY_MS) before fetching the records. */
#define SCAN_POLL_COUNT 30
#define SCAN_POLL_DELAY_MS 200
static EventGroupHandle_t s_scan_events;
#define SCAN_DONE_BIT BIT1

/* ---- HTTP handlers ---- */


static esp_err_t send_response(httpd_req_t *req, const char *type,
                               const char *body, int len) {
    httpd_resp_set_type(req, type);
    return httpd_resp_send(req, body, len == -1 ? HTTPD_RESP_USE_STRLEN : len);
}

static esp_err_t handle_root(httpd_req_t *req) {
    if (req->method != HTTP_GET) {
        httpd_resp_set_status(req, "405 Method Not Allowed");
        return httpd_resp_send(req, NULL, 0);
    }
    return send_response(req, "text/html; charset=utf-8", PORTAL_HTML_PAGE, -1);
}

/** Current configuration as JSON, for form prefill. Secrets (wifi password,
 *  MQTT password, OTA token) are masked as "********" so they never leave
 *  the device; the page treats that sentinel as "leave unchanged" and the
 *  save handler maps it back to the stored value. */
static esp_err_t handle_config_get(httpd_req_t *req) {
    if (req->method != HTTP_GET) {
        httpd_resp_set_status(req, "405 Method Not Allowed");
        return httpd_resp_send(req, NULL, 0);
    }
    bedrest_config_t cfg;
    if (!bedrest_config_load(&cfg)) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"no config\"}", -1);
    }
    static const char MASKED[] = "********";
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"oom\"}", -1);
    }
    cJSON_AddStringToObject(root, "ssid", cfg.ssid);
    cJSON_AddStringToObject(root, "pass", cfg.pass[0] ? MASKED : "");
    cJSON_AddStringToObject(root, "mqtt_uri", cfg.mqtt_uri);
    cJSON_AddStringToObject(root, "mqtt_user", cfg.mqtt_user);
    cJSON_AddStringToObject(root, "mqtt_pass",
                            cfg.mqtt_pass[0] ? MASKED : "");
    cJSON_AddStringToObject(root, "bed_mac", cfg.bed_mac);
    cJSON_AddStringToObject(root, "label", cfg.label);
    cJSON_AddStringToObject(root, "ota_url_base", cfg.ota_url_base);
    cJSON_AddStringToObject(root, "ota_token",
                            cfg.ota_token[0] ? MASKED : "");
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"oom\"}", -1);
    }
    esp_err_t err = send_response(req, "application/json", json, -1);
    free(json);
    return err;
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *data) {
    if (event_id == WIFI_EVENT_SCAN_DONE && s_scan_events != NULL) {
        xEventGroupSetBits(s_scan_events, SCAN_DONE_BIT);
    }
}

static esp_err_t handle_scan(httpd_req_t *req) {
    wifi_ap_record_t ap_records[SCAN_RESULTS_MAX];
    uint16_t num = SCAN_RESULTS_MAX;
    esp_err_t err;
    /* Wait for the initial scan to finish (event-driven, with a bounded
     * fallback poll), then fetch the record list. */
    if (s_scan_events != NULL) {
        xEventGroupWaitBits(s_scan_events, SCAN_DONE_BIT, pdFALSE, pdTRUE,
                            pdMS_TO_TICKS(SCAN_POLL_COUNT * SCAN_POLL_DELAY_MS));
    }
    err = esp_wifi_scan_get_ap_records(&num, ap_records);
    if (err != ESP_OK) {
        /* Scan still running or failed: retry briefly before giving up. */
        for (int attempt = 0; attempt < SCAN_RETRY_COUNT && err != ESP_OK;
             attempt++) {
            vTaskDelay(pdMS_TO_TICKS(SCAN_RETRY_DELAY_MS));
            err = esp_wifi_scan_get_ap_records(&num, ap_records);
        }
    }
    if (err != ESP_OK || num == 0) {
        return send_response(req, "application/json", "[]", -1);
    }

    /* Deduplicate: keep one entry per SSID. Built with cJSON so arbitrary
     * (potentially hostile) neighbor SSIDs are properly escaped. */
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) {
        return send_response(req, "application/json", "[]", -1);
    }
    for (uint16_t i = 0; i < num; i++) {
        const char *ssid = (const char *)ap_records[i].ssid;
        if (ssid[0] == '\0') {
            continue;
        }
        bool dup = false;
        for (uint16_t j = 0; j < i; j++) {
            if (strcmp(ssid, (const char *)ap_records[j].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        /* cJSON escapes the string when printing; cap list length so a
         * wall of SSIDs can't overflow the output buffer. */
        if ((int)cJSON_GetArraySize(arr) >= SCAN_LIST_MAX ||
            !cJSON_AddItemToArray(arr, cJSON_CreateString(ssid))) {
            break;
        }
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (json == NULL) {
        return send_response(req, "application/json", "[]", -1);
    }
    /* httpd_resp_send copies the payload before returning, so it is safe to
     * free `json` right after. */
    esp_err_t err2 = send_response(req, "application/json", json, -1);
    free(json);
    return err2;
}

/** Read up to sizeof(buf)-1 bytes of the request body; returns bytes read,
 *  or -1 if the body is larger than the buffer (callers then reject). */
static int read_body(httpd_req_t *req, char *buf, size_t buf_size) {
    int total = req->content_len;
    if (total < 0 || (size_t)total >= buf_size) {
        return -1;
    }
    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            break; /* client hung up or error */
        }
        received += r;
    }
    if (received != total) {
        return -1;
    }
    buf[received] = '\0';
    return received;
}

/** Extract one string field into dst (bounded). Returns:
 *   1 = copied in full (or absent/empty and dst left as-is)
 *   0 = field absent or not a string (optional fields: fine)
 *  -1 = present but too long for dst — callers reject rather than store a
 *      silently truncated value (e.g. a clipped WiFi password). */
static int get_field_str(const cJSON *obj, const char *key, char *dst,
                         size_t dst_size) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (item == NULL || !cJSON_IsString(item)) {
        return 0;
    }
    if (strlen(item->valuestring) >= dst_size) {
        return -1;
    }
    strlcpy(dst, item->valuestring, dst_size);
    return 1;
}

static esp_err_t handle_save(httpd_req_t *req) {
    if (req->method != HTTP_POST) {
        httpd_resp_set_status(req, "405 Method Not Allowed");
        return httpd_resp_send(req, NULL, 0);
    }

    /* Largest form payload we accept: the fields are each capped by
     * config_store.h limits plus JSON overhead; read_body() rejects anything
     * larger rather than truncating. */
    char buf[1024];
    if (read_body(req, buf, sizeof(buf)) < 0) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"body too large\"}", -1);
    }

    /* Parse the form's flat JSON object properly: escaped characters in
     * values (e.g. a WiFi password containing quotes) survive intact, and
     * malformed bodies are rejected instead of half-parsed. */
    cJSON *root = cJSON_Parse(buf);
    if (root == NULL || !cJSON_IsObject(root)) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"invalid json\"}", -1);
    }

    bedrest_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    bool too_long = false;
    too_long |= get_field_str(root, "ssid", cfg.ssid, sizeof(cfg.ssid)) < 0;
    too_long |= get_field_str(root, "pass", cfg.pass, sizeof(cfg.pass)) < 0;
    too_long |= get_field_str(root, "mqtt_uri", cfg.mqtt_uri, sizeof(cfg.mqtt_uri)) < 0;
    too_long |= get_field_str(root, "mqtt_user", cfg.mqtt_user, sizeof(cfg.mqtt_user)) < 0;
    too_long |= get_field_str(root, "mqtt_pass", cfg.mqtt_pass, sizeof(cfg.mqtt_pass)) < 0;
    too_long |= get_field_str(root, "bed_mac", cfg.bed_mac, sizeof(cfg.bed_mac)) < 0;
    too_long |= get_field_str(root, "label", cfg.label, sizeof(cfg.label)) < 0;
    too_long |= get_field_str(root, "ota_url_base", cfg.ota_url_base,
                              sizeof(cfg.ota_url_base)) < 0;
    too_long |= get_field_str(root, "ota_token", cfg.ota_token,
                              sizeof(cfg.ota_token)) < 0;
    cJSON_Delete(root);

    if (too_long) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"field too long\"}", -1);
    }

    /* Secret round-trip: GET /config masks non-empty secrets as "********"
     * so the form can prefill without leaking them. If a masked value comes
     * back unchanged, restore the stored secret; an empty field explicitly
     * clears it; anything else replaces it. */
    bedrest_config_t stored;
    bool have_stored = bedrest_config_load(&stored);
    if (have_stored) {
        struct { char *field; const char *stored_val; size_t field_size; } secrets[] = {
            {cfg.pass,      stored.pass,      sizeof(cfg.pass)},
            {cfg.mqtt_pass, stored.mqtt_pass, sizeof(cfg.mqtt_pass)},
            {cfg.ota_token, stored.ota_token, sizeof(cfg.ota_token)},
        };
        for (size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); i++) {
            if (strcmp(secrets[i].field, "********") == 0) {
                strlcpy(secrets[i].field, secrets[i].stored_val,
                        secrets[i].field_size);
            }
        }
    }

    uint8_t mac[BEDREST_MAC_BYTES];
    /* Reject over-long WiFi credentials with a specific message: accepting
     * them would save config that bedrest_config_load rejects at boot,
     * bouncing the device back to the portal in a loop. Limits are the ones
     * wifi_sta_config_t can actually represent (see config_store.h). */
    if (strlen(cfg.ssid) > BEDREST_SSID_MAX_LEN ||
        strlen(cfg.pass) > BEDREST_PASS_MAX_LEN) {
        /* The format below is ~60 fixed chars plus up to 3 digits per limit
         * value; 96 bytes cannot truncate. */
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "{\"ok\":false,\"error\":\"wifi ssid max %d chars, "
                 "password max %d\"}",
                 BEDREST_SSID_MAX_LEN, BEDREST_PASS_MAX_LEN);
        return send_response(req, "application/json", msg, -1);
    }
    if (cfg.ssid[0] == '\0' || cfg.mqtt_uri[0] == '\0' ||
        !bedrest_config_mac_bytes(&cfg, mac) ||
        !bedrest_config_label_valid(cfg.label)) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"invalid fields\"}", -1);
    }

    esp_err_t err = bedrest_config_save(&cfg);
    if (err != ESP_OK) {
        /* The format is ~30 fixed chars plus one signed decimal error code;
         * 64 bytes cannot truncate. */
        char msg[64];
        snprintf(msg, sizeof(msg), "{\"ok\":false,\"error\":\"nvs %d\"}", (int)err);
        return send_response(req, "application/json", msg, -1);
    }

    ESP_LOGI(TAG, "Config saved");
    send_response(req, "application/json", "{\"ok\":true}", -1);
    if (s_config_mode && s_on_config_saved != NULL) {
        /* Always-on mode: apply live, no reboot. */
        s_on_config_saved();
    } else {
        /* Captive-portal mode: tear down and reboot into normal mode. */
        xEventGroupSetBits(s_portal_done, PORTAL_DONE_BIT);
    }
    return ESP_OK;
}

/* ---- Captive-portal probe redirects (iOS / Android / Windows) ----
 *
 * The DNS hijack below sends every lookup to the AP's own IP, so these OS
 * probe URLs reach us and we answer with what each OS expects: a 302 to the
 * canonical success URL makes iOS/Android show the "network available" page,
 * and matching the exact expected body makes Windows NCSI report success. */
static esp_err_t redirect_to(httpd_req_t *req, const char *url) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", url);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t handle_hotspot_detect(httpd_req_t *req) {
    return redirect_to(req, "http://captive.apple.com/hotspot-detect.html");
}

/* Android: probe expects HTTP 204 No Content. */
static esp_err_t handle_generate_204(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* Windows NCSI: /connecttest.txt expects this exact body with a 200. */
static esp_err_t handle_connecttest(httpd_req_t *req) {
    static const char ok_body[] = "Microsoft Connect Test";
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, (const char *)ok_body, sizeof(ok_body) - 1);
}

/* ---- portal task ---- */

/** Start httpd and register the shared URI table. Returns the server handle
 *  or NULL on failure. `with_probes` adds the OS captive-portal detection
 *  endpoints (only meaningful behind the DNS hijack). */
static httpd_handle_t start_config_server(bool with_probes) {
    httpd_handle_t server = NULL;
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.lru_purge_enable = true;
    /* The config handlers copy whole bedrest_config_t structs (~500 B each)
     * and run cJSON; the 4 KB default overflows on IDF 5.3 (observed as a
     * stack overflow in task httpd during POST /save). */
    http_cfg.stack_size = 8192;
    if (httpd_start(&server, &http_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed");
        return NULL;
    }

    static const httpd_uri_t uris[] = {
        {"/", HTTP_GET, handle_root, NULL},
        {"/config", HTTP_GET, handle_config_get, NULL},
        {"/scan", HTTP_GET, handle_scan, NULL},
        {"/save", HTTP_POST, handle_save, NULL},
        /* OS captive-portal detection probes. */
        {"/hotspot-detect.html", HTTP_GET, handle_hotspot_detect, NULL},
        {"/generate_204", HTTP_GET, handle_generate_204, NULL},
        {"/connecttest.txt", HTTP_GET, handle_connecttest, NULL},
    };
    size_t count = with_probes ? sizeof(uris) / sizeof(uris[0])
                               : sizeof(uris) / sizeof(uris[0]) - 3;
    for (size_t i = 0; i < count; i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    return server;
}

static void portal_task(void *arg) {
    /* Point DNS answers at the AP's own address so OS probes land on our
     * httpd; must run after esp_netif_create_default_wifi_ap() assigned it. */
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap_netif != NULL) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(ap_netif, &ip) == ESP_OK &&
            ip.ip.addr != 0) {
            portal_dns_set_ap_ip(ip.ip.addr);
            ESP_LOGI(TAG, "Captive portal DNS answers point at " IPSTR,
                     IP2STR(&ip.ip));
        }
    }

    httpd_handle_t server = start_config_server(true);
    if (server == NULL) {
        vTaskDelete(NULL);
        return;
    }

    ESP_ERROR_CHECK(portal_dns_start());

    ESP_LOGI(TAG, "Captive portal ready at http://192.168.4.1/");

    xEventGroupWaitBits(s_portal_done, PORTAL_DONE_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    /* Let the confirmation response reach the client before tearing down. */
    vTaskDelay(pdMS_TO_TICKS(500));
    httpd_stop(server);
    portal_dns_stop();
    esp_wifi_stop();

    ESP_LOGI(TAG, "Portal torn down; rebooting into normal mode");
    esp_restart();
}

/* ---- public API ---- */

void bedrest_portal_set_saved_callback(config_saved_fn_t fn) {
    s_on_config_saved = fn;
}

esp_err_t bedrest_config_http_start(void) {
    if (s_scan_events == NULL) {
        s_scan_events = xEventGroupCreate();
    }
    if (s_portal_done == NULL) {
        s_portal_done = xEventGroupCreate();
    }
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &wifi_event_handler, NULL, NULL));

    s_config_mode = true;
    if (start_config_server(false) == NULL) {
        return ESP_FAIL;
    }
    /* Kick off a scan so /scan has results right away. */
    wifi_scan_config_t scan_cfg = {.show_hidden = false};
    esp_wifi_scan_start(&scan_cfg, false);

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
            ESP_LOGI(TAG, "Config UI on STA: http://" IPSTR "/", IP2STR(&ip.ip));
        }
    }
    return ESP_OK;
}

esp_err_t bedrest_portal_start(void) {
    s_portal_done = xEventGroupCreate();
    s_scan_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &wifi_event_handler, NULL, NULL));

    /* SoftAP interface. */
    esp_netif_create_default_wifi_ap();

    uint8_t mac[BEDREST_MAC_BYTES];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    /* "bedrest-setup-" + 2 MAC bytes as 4 hex digits; sized from the literal
     * so the strlcpy into wc.ap.ssid (32 bytes) can never truncate. */
    char ap_ssid[sizeof("bedrest-setup-") + 2 * 2 + 1];
    snprintf(ap_ssid, sizeof(ap_ssid), "bedrest-setup-%02X%02X",
             mac[BEDREST_MAC_BYTES - 2], mac[BEDREST_MAC_BYTES - 1]);

    wifi_config_t wc = {0};
    strlcpy((char *)wc.ap.ssid, ap_ssid, sizeof(wc.ap.ssid));
    wc.ap.channel = 1;
    wc.ap.max_connection = 4;
    wc.ap.authmode = WIFI_AUTH_OPEN; /* open during setup, by design */

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "SoftAP started: %s (open)", ap_ssid);

    /* Kick off a scan (non-blocking) so /scan has results right away. The
     * SCAN_DONE event above tells handle_scan() when the list is ready. */
    wifi_scan_config_t scan_cfg = {.show_hidden = false};
    esp_wifi_scan_start(&scan_cfg, false);

    xTaskCreate(portal_task, "portal", 8192, NULL, 5, NULL);
    return ESP_OK;
}
