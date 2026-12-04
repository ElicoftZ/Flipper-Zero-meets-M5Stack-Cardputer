idf_component_register(
    SRCS
        "ble_serial.c"
    INCLUDE_DIRS "."
    REQUIRES bt furi_ble
    PRIV_REQUIRES nvs_flash flipper_protobuf furi_hal
)
