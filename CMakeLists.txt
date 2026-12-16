cmake_minimum_required(VERSION 3.25)
# Pico SDK
set(PICO_SDK_PATH ${CMAKE_CURRENT_SOURCE_DIR}/ext/pico-sdk)
include(pico_sdk_import.cmake)

project(SD2PSXTD LANGUAGES C CXX ASM)

pico_sdk_init()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

option(SD2PSX_WITH_PSRAM "Build SD2PSX with PSRAM support" ON)
option(SD2PSX_WITH_GUI   "Build SD2PSX with GUI support" ON)
option(SD2PSX_WITH_LED   "Build SD2PSX with LED support" OFF)
option(SD2PSX_WITH_MX4SIO "Build experimental MX4SIO mode" ON)
option(DEBUG_USB_UART "Activate UART over USB for debugging" OFF)

# variants
include(misc/variants.cmake)
if (NOT DEFINED SD2PSX_WITH_DEVLINK)
    set(SD2PSX_WITH_DEVLINK ${SD2PSX_WITH_DEVLINK_DEFAULT})
endif()

# set proper target name
set(TARGET_NAME)
if (DEBUG_USB_UART)
    string(TOLOWER "${VARIANT}-debug" TARGET_NAME PARENT_SCOPE)
else()
    string(TOLOWER "${VARIANT}" TARGET_NAME PARENT_SCOPE)
endif()

message(STATUS "Building ${TARGET_NAME}")


# Add all subdirectories for sub-targets

add_subdirectory(database)
add_subdirectory(src/version)
add_subdirectory(src/usb)
add_subdirectory(src/ps2)
add_subdirectory(src/ps1)
if (SD2PSX_WITH_PSRAM)
    add_subdirectory(src/psram)
endif()
add_subdirectory(ext/)
add_subdirectory(src/gui)

# SD2PSX Main Lib

add_executable(${TARGET_NAME}
    src/main.c
    src/ps2.c
    src/ps1.c
    src/game_db/game_db.c
    src/wear_leveling/wear_leveling.c
    src/wear_leveling/wear_leveling_rp2040_flash.c

    ext/fnv/hash_64a.c
)

target_compile_definitions(
    ${TARGET_NAME} PUBLIC
    PICO_XOSC_STARTUP_DELAY_MULTIPLIER=64
)

target_include_directories(${TARGET_NAME} PUBLIC
    ext/fnv
)

if (SD2PSX_WITH_DEVLINK)
    target_sources(${TARGET_NAME} PRIVATE
        src/devlink/mode.c
        src/devlink/cdc.c
        src/devlink/sio.c
        src/devlink/bridge.c
        src/devlink/protocol/frame.c
        src/devlink/protocol/link.c
        src/devlink/protocol/usb.c
    )
    target_compile_definitions(${TARGET_NAME} PRIVATE DL_LINK_SLOTS=4)
    target_include_directories(${TARGET_NAME} PRIVATE src/devlink/protocol)
    configure_file(src/devlink/sio.pio ${CMAKE_CURRENT_BINARY_DIR}/devlink/sio.pio)
    pico_generate_pio_header(${TARGET_NAME} ${CMAKE_CURRENT_BINARY_DIR}/devlink/sio.pio)
    set_source_files_properties(src/devlink/sio.c PROPERTIES COMPILE_DEFINITIONS
        "PIN_PSX_ACK=${PIN_PSX_ACK};PIN_PSX_SEL=${PIN_PSX_SEL};PIN_PSX_CLK=${PIN_PSX_CLK};PIN_PSX_CMD=${PIN_PSX_CMD};PIN_PSX_DAT=${PIN_PSX_DAT}")
endif()

if (SD2PSX_WITH_MX4SIO)
    target_sources(${TARGET_NAME} PRIVATE src/mx4sio/mx4sio.c src/mx4sio/mx4sio_card.c)
    target_link_libraries(${TARGET_NAME} PRIVATE hardware_dma)
    configure_file(src/mx4sio/mx4sio_spi.pio ${CMAKE_CURRENT_BINARY_DIR}/mx4sio/mx4sio_spi.pio)
    pico_generate_pio_header(${TARGET_NAME} ${CMAKE_CURRENT_BINARY_DIR}/mx4sio/mx4sio_spi.pio)
    set_source_files_properties(src/mx4sio/mx4sio_card.c PROPERTIES COMPILE_DEFINITIONS
        "PIN_PSX_ACK=${PIN_PSX_ACK};PIN_PSX_SEL=${PIN_PSX_SEL};PIN_PSX_CLK=${PIN_PSX_CLK};PIN_PSX_CMD=${PIN_PSX_CMD};PIN_PSX_DAT=${PIN_PSX_DAT}")
endif()

# See __wrap_dcd_edpt_clear_stall in src/usb/usb_dcd_clear_stall.c.
target_sources(${TARGET_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/usb/usb_dcd_clear_stall.c)
target_link_options(${TARGET_NAME} PRIVATE -Wl,--wrap=dcd_edpt_clear_stall)
target_link_libraries(${TARGET_NAME}
    PRIVATE
        pico_stdlib
        pico_multicore
        hardware_pio
        hardware_i2c
        hardware_flash
        gamedb
        sd2psx_version
        sd2psx_common
        sd2psx_gui
        ps1_card
        ps2_card
        sd2psx_usb
        sd_fat
        tinyusb_device
        tinyusb_board
)

add_dependencies(${TARGET_NAME} gamedb)
# The linker reserves the PS1 card image on boards without external RAM.
if (NOT SD2PSX_WITH_PSRAM)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/misc/card_cache.ld" CARD_CACHE_LAYOUT)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS misc/card_cache.ld)
endif()
configure_file(memmap_custom.ld "${CMAKE_CURRENT_BINARY_DIR}/firmware.ld" @ONLY)
set_target_properties(${TARGET_NAME} PROPERTIES PICO_TARGET_LINKER_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/firmware.ld")

# Common Lib

add_library(sd2psx_common STATIC
                ${CMAKE_CURRENT_SOURCE_DIR}/src/util.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/debug.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/des.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/keystore.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/settings.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/bigmem.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/card_config.c
                ${CMAKE_CURRENT_SOURCE_DIR}/src/serial_input.c)

if (NOT SD2PSX_WITH_PSRAM)
    target_compile_definitions(sd2psx_common PUBLIC LINKER_CARD_CACHE=1)
endif()

target_include_directories(sd2psx_common
                PUBLIC
                    ${CMAKE_CURRENT_SOURCE_DIR}/src
                PRIVATE )
target_link_libraries(sd2psx_common PRIVATE sd2psx_version)
# Display, menus and buttons live in src/gui; common code calls into them.
target_link_libraries(sd2psx_common PUBLIC sd2psx_gui)

target_link_libraries(sd2psx_common
                    PRIVATE
                        sd_fat
                        pico_platform_headers
                        hardware_flash
                        hardware_gpio
                        hardware_watchdog
                        pico_multicore
                        pico_time
                        pico_stdio_usb_headers
                        inih)

target_compile_options(sd2psx_common
                        PUBLIC
                            -Wall -Wextra
                            -fno-jump-tables)

target_compile_definitions(sd2psx_common PUBLIC
                            USE_SPI_ARRAY_TRANSFER=1
                            WITH_DEVLINK=$<BOOL:${SD2PSX_WITH_DEVLINK}>
                            WITH_MX4SIO=$<BOOL:${SD2PSX_WITH_MX4SIO}>)
if (SD2PSX_WITH_PSRAM)
    target_compile_definitions(sd2psx_common PUBLIC "WITH_PSRAM=1")
endif()

if (SD2PSX_WITH_GUI)
    target_compile_definitions(sd2psx_common PUBLIC "WITH_GUI=1")
endif()

if (SD2PSX_WITH_LED)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/src/led)
    target_link_libraries(sd2psx_common
                PUBLIC
                    sd2psx_led)


endif()

set_target_properties(sd2psx_common PROPERTIES PICO_TARGET_LINKER_SCRIPT ${CMAKE_SOURCE_DIR}/memmap_custom.ld)

pico_add_extra_outputs(${TARGET_NAME})
set_property(TARGET ${TARGET_NAME} APPEND_STRING PROPERTY LINK_FLAGS "-Wl,--print-memory-usage")



if(DEBUG_USB_UART)
    set(DEBUG_STARTUP_DELAY 0 CACHE STRING "Startup Delay for Debug Output")
    if (NOT ${DEBUG_STARTUP_DELAY} MATCHES "[0-9]+")
        message(FATAL_ERROR "Misconfigured Debug Startup Delay: ${DEBUG_STARTUP_DELAY}")
    endif()
    target_compile_definitions(sd2psx_common PUBLIC -DDEBUG_USB_UART -DMMCE_DEBUG
                               -DDEBUG_STARTUP_DELAY_MS=${DEBUG_STARTUP_DELAY}*1000
                               -DPICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0)
    pico_enable_stdio_usb(${TARGET_NAME} 1)
else()
    target_compile_definitions(sd2psx_common PUBLIC -DPICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0)
    pico_enable_stdio_usb(${TARGET_NAME} 1)
endif()
