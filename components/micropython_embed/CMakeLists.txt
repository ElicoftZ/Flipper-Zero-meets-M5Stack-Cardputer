# MicroPython embed-port core for the Python app.
#
# tools/micropython_embed.sh fills py/, port/, extmod/, shared/ and genhdr/.
# The generated sources are committed, so a normal firmware build needs no
# MicroPython checkout, network or host compiler. Until the script has run,
# this component is an empty interface and the Python app shows a clear
# "MicroPython core not built" message instead of failing to link.

file(GLOB_RECURSE MPY_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/py/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/port/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/extmod/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/shared/runtime/*.c")

# python_runtime.c owns the stdout HAL hooks, so drop the embed port's
# printf-only mphalport.c and avoid duplicate symbols.
list(FILTER MPY_SOURCES EXCLUDE REGEX "/port/mphalport\\.c$")
list(FILTER MPY_SOURCES EXCLUDE REGEX "/py/main\\.c$")

if(MPY_SOURCES)
    idf_component_register(
        SRCS ${MPY_SOURCES}
        INCLUDE_DIRS "." "genhdr" "port" "shared/runtime"
        REQUIRES furi
    )
else()
    idf_component_register(INCLUDE_DIRS ".")
endif()
