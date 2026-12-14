/**
 * DNS hijack for captive-portal detection — see portal_dns.h.
 */
#include "portal_dns.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "lwip/sockets.h"
#include "lwip/netdb.h"

static const char *TAG = "portal_dns";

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

/* DNS UDP datagrams never exceed 512 bytes (classic DNS limit, and what the
 * receive buffer below is sized for); dns_answer() re-checks len itself. */
#define DNS_MAX_DATAGRAM 512
/* Size of one appended A-record answer: name pointer (2) + type (2) + class
 * (2) + ttl (4) + rdlen (2) + 4-byte rdata. */
#define DNS_ANSWER_RECORD_LEN 16

/* UDP socket for the DNS task; signaled to exit via shutdown(). */
static volatile int s_dns_sock = -1;

/** Minimal DNS wire format: copy the question section verbatim and answer
 *  with a single A record pointing at the AP's address. Phones/OSes treat
 *  that as "no internet here" and open their captive-portal probe URL. */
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
         * (see redirect handlers in portal_http.c). Fall back to 0.0.0.0 if
         * unknown — still triggers captive-portal detection, just without
         * the HTTP handshake that iOS needs. */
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

esp_err_t portal_dns_start(void) {
    BaseType_t ok = xTaskCreate(dns_task, "portal_dns", 4096, NULL, 4, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void portal_dns_set_ap_ip(uint32_t ap_ip) {
    s_ap_ip = ap_ip;
}

void portal_dns_stop(void) {
    if (s_dns_sock >= 0) {
        shutdown(s_dns_sock, SHUT_RDWR); /* unblock recvfrom */
    }
}