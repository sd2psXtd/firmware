#include <serial_input.h>
#include <string.h>
#include <stdio.h>

#if WITH_LED
#include "led.h"
#endif
#include "pico/stdio.h"
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "flashmap.h"
#include "hardware/clocks.h"
#include "hardware/sync.h"
#include "hardware/structs/bus_ctrl.h"

#include "input.h"
#include "config.h"
#include "debug.h"
#if WITH_DEVLINK
#include "devlink/mode.h"
#endif
#include "pico/time.h"
#include "sd.h"
#if WITH_MX4SIO
#include "mx4sio/mx4sio.h"
#if WITH_GUI
#include "gui.h"
#include "oled.h"
#endif
#endif
#include "settings.h"
#include "usb/usb_session.h"
#include "usb/usb_storage.h"
#if WITH_PSRAM
#include "psram.h"
#endif

#include "ps2.h"
#include "ps2/mmceman/ps2_mmceman.h"
#include "ps1.h"

#include "game_db/game_db.h"
#include "version.h"


uint flash_capacity = 0;
uint flash_border = 0;


/* reboot to bootloader if either button is held on startup
   to make the device easier to flash when assembled inside case */
static void check_bootloader_reset(void) {
    /* make sure at least DEBOUNCE interval passes or we won't get inputs */
    for (int i = 0; i < 2 * DEBOUNCE_MS; ++i) {
        input_task();
        sleep_ms(1);
    }

    if (input_is_down_raw(0) || input_is_down_raw(1))
        reset_usb_boot(0, 0);
}

static void debug_task(void) {
    bool wrote_debug_output = false;
    while (true) {
        char ch = debug_get();
        if (ch) {
            if (!wrote_debug_output) {
                serial_input_begin_output();
            }
            wrote_debug_output = true;
            #if DEBUG_USB_UART
                putchar(ch);
            #else
                if (ch == '\n')
                    uart_putc_raw(UART_PERIPH, '\r');
                uart_putc_raw(UART_PERIPH, ch);
            #endif
        } else {
            break;
        }
    }

    if (wrote_debug_output)
        serial_input_notify_output();
    serial_input_process();
}


/* What runs for one USB session: card emulation, or a USB mode that replaces it. */
typedef struct {
    const char *name;
    void (*init)(void);
    bool (*task)(void);
    void (*deinit)(void);
} run_mode_t;

static const run_mode_t run_mode_ps1 = {"PS1", ps1_init, ps1_task, ps1_deinit};
static const run_mode_t run_mode_ps2 = {"PS2", ps2_init, ps2_task, ps2_deinit};
static const run_mode_t run_mode_storage = {"USB storage", usb_storage_init, usb_storage_task, usb_storage_deinit};
#if WITH_DEVLINK
static const run_mode_t run_mode_devlink = {"DevLink", devlink_mode_init, devlink_mode_task, devlink_mode_deinit};
#endif

#if WITH_MX4SIO
/* Match the PS2 card-switch delay so the console can observe the old
 * device's absence before the other protocol starts responding. */
#define MX4SIO_DISCONNECT_MS 500
static bool mx4sio_owns_sd;

#if WITH_GUI
static void mx4sio_update_display(void) {
    mx4sio_status_t status;
    mx4sio_get_status(&status);
    gui_mx4sio_status(status.sectors, status.blocks_read, status.blocks_written,
                      status.write_errors);
}
#endif

static void mx4sio_init(void) {
#if WITH_GUI
    gui_init();
#endif
    usb_session_set_reset_blocked(true);
    mx4sio_owns_sd = sd_unmount();
    if (!mx4sio_owns_sd) {
        usb_session_set_reset_blocked(false);
        puts("MX4SIO: SD handover failed");
        return;
    }

    settings_save_mx4sio();
    mx4sio_report_removed(); /* the PS2 sees the card being inserted */
    sleep_ms(MX4SIO_DISCONNECT_MS);
    if (!mx4sio_start()) {
        puts("MX4SIO: SD setup failed");
        return;
    }
#if WITH_GUI
    mx4sio_update_display();
    gui_mx4sio(true);
#endif
}

static bool mx4sio_runnable(void) {
    if (!mx4sio_is_running()) {
        settings_set_mx4sio(false);
        return false;
    }
    if (mx4sio_exit_requested()) {
        puts("MX4SIO: exit command from the PS2");
        settings_set_mx4sio(false);
        return false;
    }
    if (!settings_get_mx4sio())
        return false;
#if WITH_GUI
    mx4sio_update_display();
    input_task();
    gui_task();
    oled_task();
#endif
    if (!settings_get_mx4sio())
        return false;
    mx4sio_task();
    return true;
}

static void mx4sio_deinit(void) {
    bool was_running = mx4sio_is_running();
    mx4sio_stop();
    settings_save_mx4sio();
    if (mx4sio_owns_sd && (!sd_sync_device() || !sd_remount()))
        fatal(ERR_SDCARD, "MX4SIO: SD remount failed");
    usb_session_set_reset_blocked(false);
    if (was_running)
        sleep_ms(MX4SIO_DISCONNECT_MS);
#if WITH_GUI
    gui_mx4sio(false);
#endif
}
static const run_mode_t run_mode_mx4sio = {"MX4SIO", mx4sio_init, mx4sio_runnable, mx4sio_deinit};
#endif
static const run_mode_t *select_run_mode(int usb_mode) {
#if WITH_MX4SIO
    if (usb_mode == USB_MODE_UART && settings_get_mx4sio())
        return &run_mode_mx4sio;
#endif
    switch (usb_mode) {
        case USB_MODE_MASS: return &run_mode_storage;
#if WITH_DEVLINK
        case USB_MODE_DEVLINK: return &run_mode_devlink;
#endif
        default: return settings_get_mode(true) == MODE_PS2 ? &run_mode_ps2 : &run_mode_ps1;
    }
}

#ifdef LINKER_CARD_CACHE
/* Called with core 1 stopped, before any PS2 or MX4SIO backend starts.
 * A PS1 session may have replaced all 128 KiB with card contents. */
static __attribute__((noinline)) void restore_card_workspace(void) {
    extern uint8_t __card_code_source[], __card_code_start[], __card_code_end[];
    extern uint8_t __card_scratch_start[], __card_scratch_end[];
    memcpy(__card_code_start, __card_code_source,
           (uintptr_t)__card_code_end - (uintptr_t)__card_code_start);
    memset(__card_scratch_start, 0,
           (uintptr_t)__card_scratch_end - (uintptr_t)__card_scratch_start);
    __dsb();
    __isb();
}
#endif

int main() {
    int mhz = 240;
    input_init();
    update_flash_capacity();
    check_bootloader_reset();

    QPRINTF("prepare...\n");

    set_sys_clock_khz(mhz * 1000, true);
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, mhz * 1000000, mhz * 1000000);

#if DEBUG_USB_UART
    /* CDC is started after selecting the USB profile below. */
#else
    stdio_uart_init_full(UART_PERIPH, UART_BAUD, UART_TX, UART_RX);
#endif

    /* set up core1 as high priority bus access */
    bus_ctrl_hw->priority |= BUSCTRL_BUS_PRIORITY_PROC1_BITS;
    while (!bus_ctrl_hw->priority_ack) {}

    QPRINTF("\n\n\nStarted! Clock %d; bus priority 0x%X\n", (int)clock_get_hz(clk_sys), (unsigned)bus_ctrl_hw->priority);
    QPRINTF("SD2PSX Version %s\n", sd2psx_version);
    QPRINTF("SD2PSX HW Variant: %s\n", sd2psx_variant);
    QPRINTF("Flash size: %d MB\n", flash_capacity / (1024 * 1024));
    QPRINTF("EEPROM base: 0x%X\n", WEAR_LEVELING_RP2040_FLASH_BASE);
    QPRINTF("CIV base: 0x%X\n", FLASH_OFF_CIV);
    QPRINTF("Splash base: 0x%X\n", FLASH_OFF_SPLASH);

    settings_init();
    usb_session_init();
#if WITH_PSRAM
    if (!psram_init())
        fatal(ERR_PSRAM, "PSRAM failed test");
#endif
    game_db_init();

#if WITH_LED
    led_init();
#endif

    while (1) {
        /* Mounts the SD card as the USB mode requires and imports settings.ini,
           which may change the modes selected below. */
        settings_prepare_session();
        usb_session_prepare();
        const run_mode_t *mode = select_run_mode(usb_session_get_mode());
        QPRINTF("Starting %s mode...\n", mode->name);

#ifdef LINKER_CARD_CACHE
        if (mode != &run_mode_ps1)
            restore_card_workspace();
#endif
        /* Enumerate as early as possible. Class requests are only handled
         * from usb_session_poll(), i.e. after mode->init() has finished (SD
         * handover for mass storage, card backend for MCA). */
        usb_session_start();
        mode->init();
        while (true) {
            usb_session_poll();
            debug_task();
            bool mode_running = mode->task();
            if (!usb_session_continue(mode_running))
                break;
        }
        usb_session_end_mode();
        mode->deinit();

        // ReArm PS2 retry counter
        ps2_mmceman_rearm_retry_counter();
    }
}
