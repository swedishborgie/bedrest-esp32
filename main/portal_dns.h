/**
 * DNS hijack for captive-portal detection.
 *
 * Runs a UDP responder on port 53 that answers every query with an A record
 * pointing at the SoftAP's own address, so phones/tablets hit the portal's
 * HTTP server when their OS probes for internet access. This is the most
 * security-sensitive code in main/ (it parses raw wire-format packets from
 * any client on the AP), which is why it lives in its own translation unit.
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"

/** Start the DNS responder task. Call after the SoftAP netif has an address;
 *  answers fall back to 0.0.0.0 until then. */
esp_err_t portal_dns_start(void);

/** Point DNS A-record answers at `ap_ip` (host order). Called by the portal
 *  task once the AP address is known. */
void portal_dns_set_ap_ip(uint32_t ap_ip);

/** Shut the responder down (unblocks its recv loop; the task closes the
 *  socket and deletes itself). */
void portal_dns_stop(void);