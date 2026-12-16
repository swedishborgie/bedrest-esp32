/**
 * Configuration web UI, served two ways:
 *
 * 1. Captive-portal provisioning (bedrest_portal_start): open SoftAP
 *    "bedrest-setup-xxxxxx" + DNS hijack so phones pop up the form when no
 *    valid config exists or WiFi never connected.
 * 2. Always-on config server (bedrest_config_http_start): the same HTTP
 *    handlers on the live interface(s) at all times, so an already-provisioned
 *    device can be reconfigured over the network without reflashing or a
 *    serial console. Saving does NOT reboot: main applies the new settings
 *    live (STA reconnect / MQTT restart).
 */
#pragma once

#include "esp_err.h"
#include "bedrest_config.h"

/** Start SoftAP + DNS hijack + HTTP portal. Does not block. */
esp_err_t bedrest_portal_start(void);

/** Start the config web UI on the current interfaces (STA and/or SoftAP).
 *  Idempotent; safe to call before/after provisioning. The UI is open by
 *  design (LAN tool); it exposes current settings with secrets masked. */
esp_err_t bedrest_config_http_start(void);

/** Install main's callback invoked after a successful POST /save in
 *  always-on mode (bedrest_config_http_start), so the new configuration can
 *  be applied live instead of rebooting. Call before starting services that
 *  depend on the config. */
void bedrest_portal_set_saved_callback(void (*fn)(void));
