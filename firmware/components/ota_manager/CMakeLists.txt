idf_component_register(
    SRCS "ota_manager.c"
    INCLUDE_DIRS "."
    REQUIRES esp_https_ota esp_http_client cc1101 wmbus_decoder display_eink log nvs_flash app_update history
             mbedtls esp_app_format bootloader_support esphome_api esp_timer nvs_config wifi_manager weather sih_wd
)
