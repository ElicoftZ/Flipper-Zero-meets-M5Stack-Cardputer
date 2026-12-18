# Board selection: pass -DFLIPPER_BOARD=<board_name> to idf.py build
# Available boards (see boards/ directory and targets/ directory):
#   m5stack_cardputer_adv   - M5Stack Cardputer ADV (default, TCA8418 keyboard)
#   m5stack_cardputer       - M5Stack Cardputer standard (74HC138 keyboard)
if(NOT DEFINED FLIPPER_BOARD)
    set(FLIPPER_BOARD "m5stack_cardputer_adv" CACHE STRING "Target board for Flipper ESP32 port")
endif()
message(STATUS "Flipper board: ${FLIPPER_BOARD}")

set(FURI_HAL_SRCS
    "furi_hal.c"
    "furi_hal_cortex.c"
    "furi_hal_memory.c"
    "furi_hal_rtc.c"
    "furi_hal_power.c"
    "furi_hal_debug.c"
    "furi_hal_interrupt.c"
    "furi_hal_bt.c"
    "furi_hal_crypto.c"
    "furi_hal_flash.c"
    "furi_hal_info.c"
    "furi_hal_region.c"
    "furi_hal_version.c"
    "furi_hal_gpio.c"
    "furi_hal_resources.c"
    "furi_hal_usb.c"
    "furi_hal_usb_cdc.c"
    "furi_hal_light.c"
    "furi_hal_vibro.c"
    "furi_hal_speaker.c"
    "furi_hal_mic.c"
    "furi_hal_display.c"
    "furi_hal_spi_bus.c"
    "furi_hal_spi.c"
    "furi_hal_subghz.c"
    "furi_hal_nfc.c"
    "furi_hal_m5unit.c"
    "furi_hal_gps.c"
    "furi_hal_random.c"
    "furi_hal_sd.c"
    "furi_hal_touch.c"
    "furi_hal_infrared.c"
    "furi_hal_rfid.c"
    "furi_hal_bq27220.c"
    "furi_hal_bq25896.c"
    "furi_hal_big_fap.c"
    "fatfs_compat.c"
    "furi_hal_serial.c"
    "furi_hal_bus.c"
    "furi_hal_module_pins.c"
    "furi_hal_diag.c"
)

set(FURI_HAL_REQUIRES
    furi toolbox input driver esp_lcd fatfs sdmmc datetime
    ble_hid ble_serial ble_profile furi_ble flipper_protobuf
    esp_adc esp_driver_rmt esp_driver_i2s nvs_flash spi_flash
)

# HID backend: TinyUSB on SoCs with USB-OTG, stub elsewhere.
if(IDF_TARGET STREQUAL "esp32s3" OR IDF_TARGET STREQUAL "esp32s2")
    list(APPEND FURI_HAL_SRCS
        "furi_hal_usb_hid_tinyusb.c"
        "furi_hal_usb_tinyusb_composite.c"
        "furi_hal_usb_msc.c"
    )
    list(APPEND FURI_HAL_REQUIRES espressif__esp_tinyusb)
else()
    list(APPEND FURI_HAL_SRCS "furi_hal_usb_hid_stub.c")
endif()

# QEMU-only display sink (see sdkconfig.qemu): composites panel rects into an
# internal framebuffer and flattens each frame to a P6 PPM capture file instead
# of pushing pixels to the ST7789 over SPI, which the emulator does not model.
# CONFIG_FLIPPER_QEMU_DISPLAY is undefined in every real-hardware build, so the
# if() is false, the source list is untouched and the firmware is byte-identical.
if(CONFIG_FLIPPER_QEMU_DISPLAY)
    list(APPEND FURI_HAL_SRCS "furi_hal_display_qemu.c")
    list(APPEND FURI_HAL_REQUIRES esp_partition)
endif()

idf_component_register(
    SRCS ${FURI_HAL_SRCS}
    INCLUDE_DIRS "." ".." "../.." "boards"
    REQUIRES ${FURI_HAL_REQUIRES}
)

# Set board include path as compile definition
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    BOARD_INCLUDE="board_${FLIPPER_BOARD}.h"
)

# Map the sdkconfig symbol to the macro furi_hal_display.c tests with #ifdef.
# Absent on real hardware: nothing is defined and the commit path is unchanged.
if(CONFIG_FLIPPER_QEMU_DISPLAY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU_DISPLAY)
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=implicit-function-declaration
    -Wno-error=builtin-declaration-mismatch
)

# QEMU bring-up: main/Kconfig.projbuild defines CONFIG_FLIPPER_QEMU (set only by
# sdkconfig.qemu), and the C sources gate the fail-soft peripheral paths on the
# FLIPPER_QEMU macro. Mapped here, per component, because CONFIG_* is only
# populated once project() has parsed the sdkconfig — too late for a top-level
# add_compile_definitions() to reach the component targets.
if(CONFIG_FLIPPER_QEMU)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU=1)
    message(STATUS "Flipper QEMU build: fail-soft peripheral init enabled")
endif()
