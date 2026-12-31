add_library(ps1_card STATIC
            ${CMAKE_CURRENT_SOURCE_DIR}/card_emu/ps1_memory_card.c
            ${CMAKE_CURRENT_SOURCE_DIR}/card_emu/ps1_card_backend.c
            ${CMAKE_CURRENT_SOURCE_DIR}/card_emu/ps1_card_backend_pio.c
            ${CMAKE_CURRENT_SOURCE_DIR}/card_emu/ps1_card_backend_mca.c
            ${CMAKE_CURRENT_SOURCE_DIR}/card_emu/ps1_mc_data_interface.c

            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_disc.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_disc_ops.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_views.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_overlay.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_burst.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_playlist.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_sound.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_commands.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_disc_commands.c
            ${CMAKE_CURRENT_SOURCE_DIR}/mmce/ps1_mmce_fs_wire.c

            ${CMAKE_CURRENT_SOURCE_DIR}/ps1_cardman.c
            ${CMAKE_CURRENT_SOURCE_DIR}/ps1_dirty.c
            ${CMAKE_CURRENT_SOURCE_DIR}/ps1_empty_card.c
)

target_include_directories(ps1_card PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(ps1_card
                        PRIVATE
                            sd2psx_common
                            sd2psx_usb
                            pico_platform_headers
                            pico_stdlib
                            pico_multicore
                            hardware_pio
                            hardware_dma
                            sd_fat
                            )

if (SD2PSX_WITH_PSRAM)
    target_link_libraries(ps1_card PRIVATE
            mce_psram)
endif()

configure_file(${CMAKE_CURRENT_LIST_DIR}/card_emu/ps1_mc_spi.pio ${CMAKE_CURRENT_BINARY_DIR}/ps1_mc_spi.pio)

pico_generate_pio_header(ps1_card ${CMAKE_CURRENT_BINARY_DIR}/ps1_mc_spi.pio)
