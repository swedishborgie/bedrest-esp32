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

#include "lwip/sockets.h"
#include "lwip/netdb.h"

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

#define SCAN_RESULTS_MAX 20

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
"<input name='ssid_manual' id='ssid_manual' placeholder='SSID (overrides list)'>"
"<label>WiFi password<input name='pass' type='password'></label>"
"<label>MQTT broker URI<input name='mqtt_uri' placeholder='mqtt://host:1883'></label>"
"<label>MQTT username<input name='mqtt_user'></label>"
"<label>MQTT password<input name='mqtt_pass' type='password'></label>"
"<label>Bed MAC address<input name='bed_mac' placeholder='AA:BB:CC:DD:EE:FF'>"
"<p class='hint'>Printed on the bed controller / see bedrest docs.</p></label>"
"<label>Bed label<input name='label' value='bed1'></label>"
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
"    bed_mac:fd.get('bed_mac'),label:fd.get('label')})})"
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
    for (int attempt = 0; attempt < 5; attempt++) {
        err = esp_wifi_scan_get_ap_records(&num, ap_records);
        if (err == ESP_OK && num > 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (err != ESP_OK || num == 0) {
        return send_response(req, "application/json", "[]", -1);
    }

    /* Deduplicate: keep one entry per SSID. */
    static char out[1200];
    int len = snprintf(out, sizeof(out), "[");
    bool first = true;
    for (uint16_t i = 0; i < num && len < (int)sizeof(out) - 48; i++) {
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
        len += snprintf(out + len, sizeof(out) - len, "%s\"%s\"", first ? "" : ",", ssid);
        first = false;
    }
    snprintf(out + len, sizeof(out) - len, "]");
    return send_response(req, "application/json", out, len);
}

static esp_err_t handle_save(httpd_req_t *req) {
    if (req->method != HTTP_POST) {
        httpd_resp_set_status(req, "405 Method Not Allowed");
        return httpd_resp_send(req, NULL, 0);
    }

    char buf[1024];
    int total = req->content_len;
    int received = 0;
    while (received < total && received < (int)sizeof(buf) - 1) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            break;
        }
        received += r;
    }
    buf[received] = '\0';

    /* Minimal flat-JSON extraction: the form sends one level of strings. */
    bedrest_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

#define GET_STR(field, key)                                            \
    do {                                                              \
        const char *needle = "\"" key "\":\"";                        \
        char *p = strstr(buf, needle);                               \
        if (p != NULL) {                                              \
            p += strlen(needle);                                      \
            char *end = strchr(p, '"');                              \
            if (end != NULL && (size_t)(end - p) < sizeof(cfg.field)) { \
                memcpy(cfg.field, p, (size_t)(end - p));             \
                cfg.field[end - p] = '\0';                           \
            }                                                         \
        }                                                             \
    } while (0)

    GET_STR(ssid, "ssid");
    GET_STR(pass, "pass");
    GET_STR(mqtt_uri, "mqtt_uri");
    GET_STR(mqtt_user, "mqtt_user");
    GET_STR(mqtt_pass, "mqtt_pass");
    GET_STR(bed_mac, "bed_mac");
    GET_STR(label, "label");
#undef GET_STR

    uint8_t mac[6];
    if (cfg.ssid[0] == '\0' || cfg.mqtt_uri[0] == '\0' ||
        !bedrest_config_mac_bytes(&cfg, mac)) {
        return send_response(req, "application/json",
                             "{\"ok\":false,\"error\":\"invalid fields\"}", -1);
    }

    esp_err_t err = bedrest_config_save(&cfg);
    if (err != ESP_OK) {
        char msg[64];
        snprintf(msg, sizeof(msg), "{\"ok\":false,\"error\":\"nvs %d\"}", (int)err);
        return send_response(req, "application/json", msg, -1);
    }

    ESP_LOGI(TAG, "Config saved");
    send_response(req, "application/json", "{\"ok\":true}", -1);
    xEventGroupSetBits(s_portal_done, PORTAL_DONE_BIT);
    return ESP_OK;
}

/* ---- DNS hijack (captive portal detection) ---- */

/* Minimal DNS wire format: copy the question section verbatim and answer
 * with a single A record pointing at 0.0.0.0. Phones/OSes treat that as
 * "no internet here" and open their captive-portal probe URL. */
static void dns_answer(uint8_t *pkt, int len) {
    if (len < (int)sizeof(struct dns_header)) {
        return;
    }
    struct dns_header *hdr = (struct dns_header *)pkt;
    uint16_t qdcount = ntohs(hdr->qd_count);
    if (qdcount == 0) {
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
        return;
    }

    uint8_t resp[512];
    if ((size_t)(q - pkt) + 16 > sizeof(resp)) {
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
        memset(a, 0, 4); a += 4; /* 0.0.0.0 */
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

    uint8_t buf[512];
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

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char ap_ssid[32];
    snprintf(ap_ssid, sizeof(ap_ssid), "bedrest-setup-%02X%02X", mac[4], mac[5]);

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
