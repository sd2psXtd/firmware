# Display, menus and buttons.
#
# The button handling (input.c) is always built: variants without a display
# (PMC_BUTTONS) still use it. The OLED, splash and LVGL GUI are only added
# with SD2PSX_WITH_GUI.

add_library(sd2psx_gui STATIC
            ${CMAKE_CURRENT_SOURCE_DIR}/input.c
)

target_include_directories(sd2psx_gui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(sd2psx_gui
                        PRIVATE
                            sd2psx_common
                            pico_stdlib
                            hardware_gpio
)

if (SD2PSX_WITH_GUI)
    target_sources(sd2psx_gui PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/gui.c
                ${CMAKE_CURRENT_SOURCE_DIR}/gui_menu.c
                ${CMAKE_CURRENT_SOURCE_DIR}/oled.c
                ${CMAKE_CURRENT_SOURCE_DIR}/splash.c
                ${CMAKE_CURRENT_SOURCE_DIR}/ui_menu.c
                ${CMAKE_CURRENT_SOURCE_DIR}/ui_theme_mono.c)

    target_link_libraries(sd2psx_gui
                PUBLIC
                    lvgl::lvgl
                PRIVATE
                    ssd1306
                    sd2psx_version
                    sd_fat
                    ps1_card
                    ps2_card
                    pico_multicore
                    hardware_i2c
                    hardware_dma
                    hardware_flash)
endif()
