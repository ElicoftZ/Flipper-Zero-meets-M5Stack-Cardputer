idf_component_register(
    SRCS
        "loader.c"
        "loader_menu.c"
        "loader_applications.c"
        "menu_custom.c"
        "apps/about_app.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS ".."
    REQUIRES furi furi_hal gui toolbox assets storage archive dialogs flipper_application momentum spi_flash locale app_update esp_partition nvs_flash
)
