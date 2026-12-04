idf_component_register(
    SRCS "ble_stack.c"
    INCLUDE_DIRS "."
    REQUIRES bt nvs_flash
)
