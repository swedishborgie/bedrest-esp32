idf_component_register(
    SRCS "main.c" "ble_bed.c" "portal.c" "ha_discovery.c"
         "motion_control.c" "mqtt_service.c" "mqtt_commands.c" "mqtt_ota.c"
         "ha_discovery_publish.c" "portal_dns.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        bedrest_config
        nvs_flash
        app_update
        esp_wifi
        esp_event
        esp_netif
        mqtt
        json
        bt
        esp_http_server
        bedrest_protocol
        ota_update
)