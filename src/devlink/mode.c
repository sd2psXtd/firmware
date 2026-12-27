#include "mode.h"

#include <stdatomic.h>

#include "bridge.h"
#include "cdc.h"
#include "pico/multicore.h"
#include "pico/platform.h"
#include "pico/time.h"
#include "settings.h"
#include "sio.h"

#if WITH_GUI
#include "gui.h"
#include "input.h"
#include "oled.h"
#endif

static bool ps2_bus;
static atomic_bool stop_requested, running, finished;

static void devlink_core1(void) {
    multicore_lockout_victim_init();
    if (devlink_sio_init(ps2_bus)) {
        atomic_store_explicit(&running, true, memory_order_release);
        uint8_t *reply = dl_bridge_reply_buffer(), *request = dl_bridge_request_buffer();
        while (!atomic_load_explicit(&stop_requested, memory_order_relaxed)) {
            dl_bridge_sio_tick(time_us_32());
            size_t reply_length = dl_bridge_sio_prepare(reply);
            size_t length = devlink_sio_exchange(reply, reply_length, request, &stop_requested);
            if (length)
                dl_bridge_sio_complete(reply, request, length);
        }
        devlink_sio_deinit();
        atomic_store_explicit(&running, false, memory_order_release);
    }
    multicore_lockout_victim_deinit();
    atomic_store_explicit(&finished, true, memory_order_release);
    for (;;)
        tight_loop_contents();
}

/* DevLink uses the bus of the saved Boot Mode, as shown in the menu. */
static bool boot_mode_ps2(void) {
    return settings_get_mode(false) == MODE_PS2;
}

void devlink_mode_init(void) {
    ps2_bus = boot_mode_ps2();
    dl_bridge_init();
    devlink_cdc_init();
    atomic_init(&stop_requested, false);
    atomic_init(&running, false);
    atomic_init(&finished, false);
#if WITH_GUI
    gui_init();
    gui_request_refresh();
#endif
    multicore_launch_core1(devlink_core1);
}

bool devlink_mode_task(void) {
    devlink_cdc_task();
#if WITH_GUI
    uint32_t to_host, to_console;
    dl_bridge_stats(&to_host, &to_console);
#if WITH_PSRAM
    bool psram_lost = !devlink_cdc_backlog_in_psram();
#else
    bool psram_lost = false;
#endif
    gui_devlink_status(atomic_load_explicit(&running, memory_order_acquire), devlink_cdc_port_open(),
                       dl_bridge_linked(), dl_bridge_stalled(), psram_lost, to_host, to_console);
    input_task();
    gui_task();
    oled_task();
#endif
    return settings_get_usb_mode(true) == USB_MODE_DEVLINK && ps2_bus == boot_mode_ps2();
}

void devlink_mode_deinit(void) {
    atomic_store_explicit(&stop_requested, true, memory_order_release);
    while (!atomic_load_explicit(&finished, memory_order_acquire))
        tight_loop_contents();
    multicore_reset_core1();
    dl_bridge_release();
}
