# Target-specific input driver selection
if(NOT DEFINED FLIPPER_BOARD)
    set(FLIPPER_BOARD "m5stack_cardputer_adv" CACHE STRING "Target board")
endif()

set(TARGET_INPUT_DIR "${CMAKE_CURRENT_LIST_DIR}/../../targets/${FLIPPER_BOARD}")

if(NOT EXISTS "${TARGET_INPUT_DIR}/target_input.c")
    message(FATAL_ERROR "No target_input.c found for board '${FLIPPER_BOARD}' at ${TARGET_INPUT_DIR}")
endif()

# QEMU bring-up: the replay source reads a script compiled into the image. It
# sits next to target_input.c; when it is absent the replay task is not started
# and the build is exactly the hardware one. CONFIG_FLIPPER_QEMU comes from
# main/Kconfig.projbuild and is only set by sdkconfig.qemu.
set(QEMU_INPUT_EMBED)
if(CONFIG_FLIPPER_QEMU AND EXISTS "${TARGET_INPUT_DIR}/qemu_input.txt")
    set(QEMU_INPUT_EMBED EMBED_FILES "${TARGET_INPUT_DIR}/qemu_input.txt")
endif()

idf_component_register(
    SRCS
        "input.c"
        "${TARGET_INPUT_DIR}/target_input.c"
    ${QEMU_INPUT_EMBED}
    INCLUDE_DIRS "." "${CMAKE_CURRENT_LIST_DIR}/../../targets"
    REQUIRES furi
    PRIV_REQUIRES furi_hal
)

if(CONFIG_FLIPPER_QEMU)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU=1)
    if(EXISTS "${TARGET_INPUT_DIR}/qemu_input.txt")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU_INPUT_SCRIPT=1)
    endif()
endif()
