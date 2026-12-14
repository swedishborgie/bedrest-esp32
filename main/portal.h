/**
 * Captive portal for one-time provisioning.
 *
 * Starts an open SoftAP ("bedrest-setup-xxxxxx"), serves a small web page
 * where the user enters WiFi / MQTT / bed settings, and runs a tiny DNS
 * responder that answers every query with 0.0.0.0 so phones/tables pop up
 * their captive-portal detection prompt automatically. After the form is
 * submitted (POST /save) the config is written to NVS and the device reboots
 * into normal mode, tearing the AP down with it.
 */
#pragma once

#include "esp_err.h"
#include "config_store.h"

/** Start SoftAP + DNS hijack + HTTP portal. Does not block. */
esp_err_t bedrest_portal_start(void);
