#pragma once

#include "lvgl.h"

#define GUI_SCREEN_IMAGE_TIMEOUT_US   (3 * 1000 * 1000)

void gui_init(void);
void gui_task(void);
void gui_usb_storage(bool enabled);
void gui_request_refresh(void);
#if WITH_MX4SIO
void gui_mx4sio(bool active);
void gui_mx4sio_status(uint32_t sectors, uint32_t blocks_read, uint32_t blocks_written,
                       uint32_t write_errors);
#endif
#if WITH_DEVLINK
/* DevLink Mode: SIO responder running, host port open, console session linked,
   PSRAM backlog lost after a stalled transfer */
void gui_devlink_status(bool running, bool port_open, bool linked, bool stalled, bool psram_lost, uint32_t to_host,
                        uint32_t to_console);
#endif
void gui_mca_mode_changed(void);
void gui_do_ps1_card_switch(void);
void gui_do_ps2_card_switch(void);

#define UI_GOTO_SCREEN(scr) do { \
    lv_scr_load(scr); \
    lv_group_focus_obj(scr); \
} while (0);
