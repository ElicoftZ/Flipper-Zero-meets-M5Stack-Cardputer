idf_component_register(
    SRCS "main.c" "jammer.c" "frames.c" "i2c_link.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi nvs_flash esp_event esp_netif esp_driver_i2c esp_timer
)
