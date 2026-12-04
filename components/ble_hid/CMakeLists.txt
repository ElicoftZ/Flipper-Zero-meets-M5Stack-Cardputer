idf_component_register(
    SRCS
        "ble_hid.c"
    INCLUDE_DIRS "."
    REQUIRES bt esp_hid furi_ble
    PRIV_REQUIRES nvs_flash
)
