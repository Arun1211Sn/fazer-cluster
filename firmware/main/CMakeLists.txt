idf_component_register(
    SRCS "main.c" "signals.c" "crc32.c" "odo_policy.c"
    INCLUDE_DIRS "."
    REQUIRES driver esp_adc esp_wifi esp_netif esp_timer nvs_flash
)
