# Display, menus and buttons.
#
# The buttons (mce_input from ext/mce_common) are always built: variants
# without a display (PMC_BUTTONS) still use them. The OLED driver, LVGL menus
# (mce_gui), splash and screens are only added with SD2PSX_WITH_GUI.

if (SD2PSX_WITH_GUI)
    add_library(sd2psx_gui STATIC
                ${CMAKE_CURRENT_SOURCE_DIR}/gui.c
                ${CMAKE_CURRENT_SOURCE_DIR}/gui_menu.c
                ${CMAKE_CURRENT_SOURCE_DIR}/splash.c)

    target_link_libraries(sd2psx_gui
                PUBLIC
                    mce_input
                    mce_gui
                PRIVATE
                    sd2psx_common
                    sd2psx_version
                    sd_fat
                    ps1_card
                    ps2_card
                    pico_stdlib
                    pico_multicore
                    hardware_i2c
                    hardware_flash)
else()
    add_library(sd2psx_gui INTERFACE)
    target_link_libraries(sd2psx_gui INTERFACE mce_input)
endif()

target_include_directories(sd2psx_gui INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
