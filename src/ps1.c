
#include <input.h>
#include <settings.h>
#include <stdio.h>
#include "pico/multicore.h"
#include "card_emu/ps1_mc_data_interface.h"
#include "debug.h"

#if WITH_LED
#include "led.h"
#endif
#if WITH_GUI
#include "gui.h"
#include "input.h"
#include "oled.h"
#elif PMC_BUTTONS
#include "input.h"
#endif
#include "ps1.h"
#include "ps1_cardman.h"
#include "ps1_dirty.h"
#include "card_emu/ps1_memory_card.h"
#include "card_emu/ps1_card_backend.h"
#include "mmce/ps1_mmce.h"
#include "mmce/ps1_mmce_fs.h"


#ifdef PMC_BUTTONS
static void ps1_update_buttons(void) {
    int button = input_get_pressed();
    switch (button) {
        case INPUT_KEY_BACK:
            ps1_mmce_prev_idx(false);
            break;
        case INPUT_KEY_PREV:
            ps1_mmce_prev_ch(false);
            break;
        case INPUT_KEY_NEXT:
            ps1_mmce_next_ch(false);
            break;
        case INPUT_KEY_ENTER:
            ps1_mmce_next_idx(false);
            break;
        case INPUT_KEY_BOOT:
            ps1_mmce_switch_bootcard(false);
            break;
        default:
            break;
    }
}
#endif

void ps1_init() {
    QPRINTF("starting in PS1 mode\n");

    ps1_cardman_init();
    ps1_dirty_init();
    ps1_mmce_fs_init();

#if WITH_GUI
    gui_init();
#endif

    multicore_launch_core1(ps1_memory_card_main);

    QPRINTF("Starting memory card... ");
    uint64_t start = time_us_64();
#if WITH_GUI
    gui_do_ps1_card_switch();
#endif
    ps1_cardman_open();
    ps1_memory_card_enter();
    uint64_t end = time_us_64();
    QPRINTF("DONE! (%d us)\n", (int)(end - start));
}

bool ps1_task() {
    bool backend_running = ps1_card_backend_task();
    ps1_mmce_fs_run();
    ps1_mmce_task();

#if WITH_GUI
    gui_task();
    input_task();
    oled_task();
#elif PMC_BUTTONS
    input_task();
    ps1_update_buttons();
#endif
#if WITH_LED
    led_task();
#endif
    ps1_mc_data_interface_task();
    int usb_mode = settings_get_usb_mode(true);
    if ((MODE_PS1 != settings_get_mode(true))
        || USB_MODE_MASS == usb_mode || USB_MODE_DEVLINK == usb_mode
#if WITH_MX4SIO
        || (usb_mode == USB_MODE_UART && settings_get_mx4sio())
#endif
        )
        return false;

    return backend_running;
}

void ps1_deinit(void) {

    ps1_memory_card_exit();

    while(ps1_dirty_activity)
        ps1_dirty_task();
    ps1_mmce_fs_reset();
    ps1_cardman_close();
    multicore_reset_core1();
}
