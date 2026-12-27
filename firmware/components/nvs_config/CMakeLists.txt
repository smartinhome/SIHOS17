idf_component_register(
    SRCS "nvs_config.c" "cfg_mirror.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash log esp_rom freertos
)
