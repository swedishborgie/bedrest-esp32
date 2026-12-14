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

#include "lwip/sockets.h"
#include "lwip/netdb.h"

#include "util.h"

/* The AP's own address, cached at portal start so dns_answer can hand out a
 * usable IP (the SoftAP default 192.168.4.1 unless configured otherwise). */
static uint32_t s_ap_ip = 0;

/* Minimal DNS header (wire format), defined locally because lwip's own
 * dns_hdr_s is only present when the DNS client is enabled. */
struct dns_header {
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
} __attribute__((packed));

static const char *TAG = "portal";

/* WiFi scan bookkeeping. The SoftAP driver holds at most a few dozen BSS
 * entries; we ask for this many and wait up to SCAN_RETRY_COUNT x
 * SCAN_RETRY_DELAY_MS for the initial scan to finish. */
#define SCAN_RESULTS_MAX 20
#define SCAN_RETRY_COUNT 5
#define SCAN_RETRY_DELAY_MS 200
/* Cap on SSIDs echoed back by /scan: bounds the JSON output even when every
 * neighbour SSID is maximal length. cJSON escapes each entry, so the printed
 * array stays well under the HTTP response limit. */
#define SCAN_LIST_MAX 16
/* DNS UDP datagrams never exceed 512 bytes (classic DNS limit, and what the
 * receive buffer below is sized for); dns_answer() re-checks len itself. */
#define DNS_MAX_DATAGRAM 512

/* Set when the user submits the form; portal task then reboots. */
static EventGroupHandle_t s_portal_done;
#define PORTAL_DONE_BIT BIT0

/* UDP socket for the DNS hijack task; signaled to exit via shutdown(). */
static volatile int s_dns_sock = -1;

/* ---- HTTP handlers ---- */

static const char HTML_PAGE[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BedREST setup</title><style>"
"body{font-family:sans-serif;max-width:420px;margin:2rem auto;padding:0 1rem}"
"h1{font-size:1.3rem}label{display:block;margin-top:.8rem;font-weight:600}"
"input,select{width:100%;padding:.5rem;margin-top:.2rem;box-sizing:border-box}"
"button{margin-top:1.2rem;width:100%;padding:.7rem;background:#0a7cff;color:#fff;"
"border:0;border-radius:6px;font-size:1rem;cursor:pointer}"
".hint{color:#666;font-size:.85rem}"
"#msg{margin-top:1rem;padding:.6rem;border-radius:6px;display:none}"
"</style></head><body>"
"<h1>BedREST setup</h1>"
"<form id='f'>"
"<label>WiFi network"
"<select id='ssid' size='5'></select></label>"
"<p class='hint'>If your network isn't listed, type it below:</p>"
"<input name='ssid_manual' id='ssid_manual' maxlength='31' placeholder='SSID (overrides list)'>"
"<label>WiFi password<input name='pass' type='password' maxlength='63'></label>"
"<label>MQTT broker URI<input name='mqtt_uri' maxlength='127' placeholder='mqtt://host:1883'></label>"
"<label>MQTT username<input name='mqtt_user' maxlength='63'></label>"
"<label>MQTT password<input name='mqtt_pass' type='password' maxlength='63'></label>"
"<label>Bed MAC address<input name='bed_mac' maxlength='17' placeholder='AA:BB:CC:DD:EE:FF'>"
"<p class='hint'>Printed on the bed controller / see bedrest docs.</p></label>"
"<label>Bed label<input name='label' value='bed1' maxlength='31'></label>"
"<p class='hint'>OTA (optional): base URL of your Gitea repo API root, e.g. "
"https://git.example/api/v1/repos/OWNER/REPO — the device appends "
"/releases/latest and /releases/download/&lt;tag&gt;/bedrest-esp32.bin itself. "
"Leave blank to disable firmware updates.</p>"
"<label>Firmware update base URL<input name='ota_url_base' maxlength='159' placeholder='https://git.example/api/v1/repos/OWNER/REPO'></label>"
"<label>Firmware update token (optional)<input name='ota_token' type='password' maxlength='63' placeholder='read-only PAT for private repos'></label>"
"<button type='submit'>Save &amp; reboot</button>"
"</form>"
"<div id='msg'></div>"
"<script>"
"fetch('/scan').then(r=>r.json()).then(list=>{"
"  const sel=document.getElementById('ssid');"
"  list.forEach(n=>{const o=document.createElement('option');o.text=n;sel.add(o);});"
"}).catch(()=>{});"
"document.getElementById('f').addEventListener('submit',e=>{"
"  e.preventDefault();"
"  const fd=new FormData(e.target);"
"  const manual=fd.get('ssid_manual');"
"  const ssid=(manual&&manual.trim())?manual:document.getElementById('ssid').value;"
"  if(!ssid){alert('Pick or type an SSID');return;}"
"  fetch('/save',{method:'POST',body:JSON.stringify({"
"    ssid:ssid,pass:fd.get('pass'),mqtt_uri:fd.get('mqtt_uri'),"
"    mqtt_user:fd.get('mqtt_user'),mqtt_pass:fd.get('mqtt_pass'),"
"    bed_mac:fd.get('bed_mac'),label:fd.get('label'),"
"    ota_url_base:fd.get('ota_url_base'),ota_token:fd.get('ota_token')})})"
"  .then(r=>r.json()).then(j=>{"
"    const m=document.getElementById('msg');m.style.display='block';"
"    if(j.ok){m.textContent='Saved! Device is rebooting...';m.style.background='#dfd';}"
"    else{m.textContent='Error: '+(j.error||'unknown');m.style.background='#fdd';}"
"  }).catch(()=>{alert('Save failed');});"
"});"
"</script></body></html>";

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
    return send_response(req, "text/html; charset=utf-8", HTML_PAGE, -1);
}

static esp_err_t handle_scan(httpd_req_t *req) {
    wifi_ap_record_t ap_records[SCAN_RESULTS_MAX];
    uint16_t num = SCAN_RESULTS_MAX;
    esp_err_t err;
    /* The initial scan may still be running; wait briefly for it. */
    for (int attempt = 0; attempt < SCAN_RETRY_COUNT; attempt++) {
        err = esp_wifi_scan_get_ap_records(&num, ap_records);
        if (err == ESP_OK && num > 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(SCAN_RETRY_DELAY_MS));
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
    xEventGroupSetBits(s_portal_done, PORTAL_DONE_BIT);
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

/* ---- DNS hijack (captive portal detection) ---- */

/* Size of one appended A-record answer: name pointer (2) + type (2) + class
 * (2) + ttl (4) + rdlen (2) + 4-byte rdata. */
#define DNS_ANSWER_RECORD_LEN 16

/* Minimal DNS wire format: copy the question section verbatim and answer
 * with a single A record pointing at 0.0.0.0. Phones/OSes treat that as
 * "no internet here" and open their captive-portal probe URL. */
static void dns_answer(uint8_t *pkt, int len) {
    if (len < (int)sizeof(struct dns_header)) {
        return;
    }
    struct dns_header *hdr = (struct dns_header *)pkt;
    uint16_t qdcount = ntohs(hdr->qd_count);
    /* Captive-portal probes always ask exactly one question; anything else
     * is not something we need to answer (and multi-question packets would
     * need per-answer bounds checks we don't bother with). */
    if (qdcount != 1) {
        return;
    }

    /* Locate the start of the answer section: skip the question name(s),
     * then qtype+qclass. We mirror the whole query into the response and
     * append answers after it. */
    uint8_t *q = pkt + sizeof(struct dns_header);
    uint8_t *end = pkt + len;
    for (uint16_t i = 0; i < qdcount && q < end; i++) {
        while (q < end && *q != 0) {
            if ((*q & 0xC0) != 0) { /* compression pointer ends the name */
                q += 2;
                goto done_names;
            }
            q += *q + 1;
        }
        q++; /* null terminator */
        q += 4; /* qtype + qclass */
    }
done_names:
    if (q > end) {
        return; /* malformed question name */
    }

    uint8_t resp[DNS_MAX_DATAGRAM];
    /* The response mirrors the query up to q, then appends exactly one
     * answer record: C0 0C name pointer (2) + type (2) + class (2) + ttl (4)
     * + rdlen (2) + 4-byte rdata = 16 bytes. Bound-check before writing,
     * not after. */
    if ((size_t)(q - pkt) + DNS_ANSWER_RECORD_LEN > sizeof(resp)) {
        return;
    }
    memcpy(resp, pkt, (size_t)(q - pkt));
    uint8_t *a = resp + (q - pkt);

    struct dns_header *rh = (struct dns_header *)resp;
    rh->flags = htons(0x8180); /* standard response, no error */
    rh->an_count = htons(qdcount);

    for (uint16_t i = 0; i < qdcount; i++) {
        *a++ = 0xC0; /* answer name: compression pointer to query name */
        *a++ = 0x0C;
        uint16_t type = htons(1);   /* A */
        uint16_t cls = htons(1);    /* IN */
        uint32_t ttl = 0;
        uint16_t rdlen = htons(4);
        memcpy(a, &type, 2); a += 2;
        memcpy(a, &cls, 2); a += 2;
        memcpy(a, &ttl, 4); a += 4;
        memcpy(a, &rdlen, 2); a += 2;
        /* Answer with the AP's own address so OS probes land on our httpd
         * (see redirect handlers above). Fall back to 0.0.0.0 if unknown —
         * still triggers captive-portal detection, just without the HTTP
         * handshake that iOS needs. */
        uint32_t ip = s_ap_ip != 0 ? s_ap_ip : 0;
        memcpy(a, &ip, 4); a += 4;
    }

    struct sockaddr_in dst;
    socklen_t dstlen = sizeof(dst);
    int sock = s_dns_sock;
    if (sock >= 0 && getpeername(sock, (struct sockaddr *)&dst, &dstlen) == 0) {
        sendto(sock, resp, (int)(a - resp), 0, (struct sockaddr *)&dst, dstlen);
    }
}

static void dns_task(void *arg) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "dns socket: %d", sock);
        vTaskDelete(NULL);
        return;
    }
    s_dns_sock = sock;

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(53);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "dns bind: %d", sock);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[DNS_MAX_DATAGRAM];
    for (;;) {
        struct sockaddr_in src;
        socklen_t srclen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&src, &srclen);
        if (n < 0) {
            break; /* socket shut down */
        }
        dns_answer(buf, n);
    }
    close(sock);
    s_dns_sock = -1;
    vTaskDelete(NULL);
}

/* ---- portal task ---- */

static void portal_task(void *arg) {
    /* Cache the AP address for DNS answers; must run after
     * esp_netif_create_default_wifi_ap() assigned it. */
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap_netif != NULL) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(ap_netif, &ip) == ESP_OK &&
            ip.ip.addr != 0) {
            s_ap_ip = ip.ip.addr;
            ESP_LOGI(TAG, "Captive portal DNS answers point at " IPSTR,
                     IP2STR(&ip.ip));
        }
    }

    httpd_handle_t server = NULL;
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.lru_purge_enable = true;
    if (httpd_start(&server, &http_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed");
        vTaskDelete(NULL);
        return;
    }

    static const httpd_uri_t uris[] = {
        {"/", HTTP_GET, handle_root, NULL},
        {"/scan", HTTP_GET, handle_scan, NULL},
        {"/save", HTTP_POST, handle_save, NULL},
        /* OS captive-portal detection probes. */
        {"/hotspot-detect.html", HTTP_GET, handle_hotspot_detect, NULL},
        {"/generate_204", HTTP_GET, handle_generate_204, NULL},
        {"/connecttest.txt", HTTP_GET, handle_connecttest, NULL},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }

    xTaskCreate(dns_task, "dns", 4096, NULL, 4, NULL);

    ESP_LOGI(TAG, "Captive portal ready at http://192.168.4.1/");

    xEventGroupWaitBits(s_portal_done, PORTAL_DONE_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    /* Let the confirmation response reach the client before tearing down. */
    vTaskDelay(pdMS_TO_TICKS(500));
    httpd_stop(server);
    if (s_dns_sock >= 0) {
        shutdown(s_dns_sock, SHUT_RDWR); /* unblock recvfrom */
    }
    esp_wifi_stop();

    ESP_LOGI(TAG, "Portal torn down; rebooting into normal mode");
    esp_restart();
}

/* ---- public API ---- */

esp_err_t bedrest_portal_start(void) {
    s_portal_done = xEventGroupCreate();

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

    /* Kick off a scan so /scan has results right away. */
    wifi_scan_config_t scan_cfg = {.show_hidden = false};
    esp_wifi_scan_start(&scan_cfg, true);

    xTaskCreate(portal_task, "portal", 8192, NULL, 5, NULL);
    return ESP_OK;
}
