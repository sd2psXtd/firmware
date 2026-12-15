#include <serial_input.h>

#if WITH_LED
#include "led.h"
#endif
#include "pico/stdio.h"
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "flashmap.h"
#include "hardware/clocks.h"
#include "hardware/structs/bus_ctrl.h"

#include "input.h"
#include "config.h"
#include "debug.h"
#if WITH_DEVLINK
#include "devlink/mode.h"
#endif
#include "pico/time.h"
#include "sd.h"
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

static const run_mode_t *select_run_mode(int usb_mode) {
    switch (usb_mode) {
        case USB_MODE_MASS: return &run_mode_storage;
#if WITH_DEVLINK
        case USB_MODE_DEVLINK: return &run_mode_devlink;
#endif
        default: return settings_get_mode(true) == MODE_PS2 ? &run_mode_ps2 : &run_mode_ps1;
    }
}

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
