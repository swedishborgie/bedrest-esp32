idf_component_register(
    SRCS "src/ota_update.c" "src/version_compare.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_https_ota esp_app_format esp_partition json mbedtls
)