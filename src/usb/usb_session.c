#include "usb_session.h"

#include <stdatomic.h>

#include "bsp/board.h"
#include "mca_device.h"
#include "mca_protocol.h"
#include "pico/bootrom.h"
#include "pico/time.h"
#include "settings.h"
#include "tusb.h"
#include "usb_drivers.h"
#include "usb_serial.h"
#if WITH_DEVLINK
#include "devlink/cdc.h"
#endif

static int session_usb_mode;
static atomic_bool reset_blocked;

static void usb_session_stop(void) {
#if WITH_DEVLINK
    if (session_usb_mode == USB_MODE_DEVLINK)
        devlink_cdc_stop();
#endif
    if (!mca_device_profile_is_mca())
        usb_serial_stop();
    tud_disconnect();
    /* Let the host see the disconnect before the next profile connects. */
    sleep_ms(20);
    tud_deinit(0);
    mca_protocol_reset();
}

void usb_session_init(void) {
    mca_protocol_init();
    board_init();
    /* Bring up the Serial port right away (serviced in the background) using
     * the flash settings; the SD settings reload restarts it only if the
     * profile changes. MCA and mass storage start right before their mode. */
    usb_session_prepare();
    if (session_usb_mode == USB_MODE_UART)
        usb_session_start();
}

void usb_session_prepare(void) {
    int usb_mode = settings_get_usb_mode(true);
    if (tud_inited()) {
        if (session_usb_mode == usb_mode)
            return;
        /* The SD settings reload may have changed the requested profile. */
        usb_session_stop();
    }
    session_usb_mode = usb_mode;
    mca_device_init(session_usb_mode == USB_MODE_MCA, mca_protocol_callbacks());
}

int usb_session_get_mode(void) {
    return session_usb_mode;
}

void usb_session_set_reset_blocked(bool blocked) {
    atomic_store_explicit(&reset_blocked, blocked, memory_order_relaxed);
}

bool usb_session_reset_allowed(void) {
    return session_usb_mode != USB_MODE_MASS &&
           !atomic_load_explicit(&reset_blocked, memory_order_relaxed);
}

void usb_session_start(void) {
    if (tud_inited())
        return;
    tusb_init();
    /* Serial is serviced in the background; mass storage (CDC + MSC) and
     * DevLink stay main-loop polled because their callbacks access the SD
     * card or the DevLink bridge. */
    if (!mca_device_profile_is_mca())
        usb_serial_start(session_usb_mode == USB_MODE_UART, session_usb_mode != USB_MODE_MASS);
}

bool usb_session_continue(bool mode_running) {
    return mode_running || !mca_protocol_idle();
}

void usb_session_poll(void) {
    if (!usb_serial_in_background())
        tud_task_ext(0, false);
}

void usb_session_end_mode(void) {
    if (session_usb_mode == USB_MODE_UART && settings_get_usb_mode(true) == USB_MODE_UART)
        return;

    if (mca_device_profile_is_mca())
        mca_protocol_drain_reply(500);
    usb_session_stop();
}

/* TinyUSB: application class drivers, tried before the built-in ones. */
usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count) {
    static usbd_class_driver_t drivers[2];
    drivers[0] = *mca_device_driver();
    drivers[1] = *usb_reset_itf_driver();
    *driver_count = 2;
    return drivers;
}

/* Serial profile: a 1200 baud "touch" reboots into BOOTSEL (Arduino style).
   Only the command port: the DevLink data port (CDC instance 1) carries any rate. */
void tud_cdc_line_coding_cb(uint8_t interface_number, cdc_line_coding_t const *coding) {
    if (interface_number == 0 && coding->bit_rate == 1200 && usb_session_reset_allowed())
        rom_reset_usb_boot_extra(-1, 0, false);
}

static void restart_cdc_transfer(void *context) {
    uint8_t ep = (uintptr_t)context;
    uint8_t instance = (ep == CDC_EP_OUT || ep == CDC_EP_IN) ? 0 : 1;
    if (ep & TUSB_DIR_IN_MASK) {
        tud_cdc_n_write_flush(instance);
    } else {
        /* Re-arm via the CDC driver without reading or flushing queued input. */
        uint8_t unused;
        tud_cdc_n_read(instance, &unused, 0);
    }
}

/* MSC and MCA handle endpoint recovery in their class drivers. CDC ignores
 * the standard request, so rearm it once TinyUSB clears its busy flag. */
void mce_usb_halt_cleared(uint8_t rhport, uint8_t ep_addr) {
    (void)rhport;
    if (session_usb_mode == USB_MODE_MCA)
        return;
    bool restart = ep_addr == CDC_EP_OUT || ep_addr == CDC_EP_IN;
#if WITH_DEVLINK
    if (session_usb_mode == USB_MODE_DEVLINK)
        restart |= ep_addr == DEVLINK_EP_OUT || ep_addr == DEVLINK_EP_IN;
#endif
    if (restart)
        usbd_defer_func(restart_cdc_transfer, (void *)(uintptr_t)ep_addr, false);
}
