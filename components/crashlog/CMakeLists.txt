# Persistent crash record: a panic writes the fault reason + backtrace PC list to
# the "crashlog" data partition before the reset, the next boot shows it.
#
# --wrap=esp_panic_handler (not a shutdown handler): a panic ends in
# esp_restart_noos() and never runs esp_register_shutdown_handler() callbacks
# (see esp_system/port/panic_handler.c:panic_restart()). Wrapping the handler
# puts our record on the panic path itself, before IDF writes its core dump.
idf_component_register(
    SRCS "crashlog.c"
    INCLUDE_DIRS "."
    REQUIRES furi furi_hal gui storage esp_partition esp_system esp_timer esp_app_format log
)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")

# xtensa_context.h (the exception frame used to walk the backtrace) only exists
# on the Xtensa targets; on RISC-V the record keeps the fault PC from panic_info_t.
idf_build_get_property(_crashlog_arch IDF_TARGET_ARCH)
if("${_crashlog_arch}" STREQUAL "xtensa")
    idf_component_optional_requires(PRIVATE xtensa)
endif()
