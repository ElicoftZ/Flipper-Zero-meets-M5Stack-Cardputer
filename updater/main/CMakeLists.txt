idf_component_register(
    SRCS "updater_main.c" "updater_screen.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_lcd
        esp_driver_spi
        esp_driver_gpio
        esp_driver_sdspi
        sdmmc
        fatfs
        vfs
        app_update
        bootloader_support
        nvs_flash
        esp_app_format
        esp_partition
)
