/* Workaround for host endpoint-halt clears on armed endpoints (see below).
 * Built only into the firmware target, next to its --wrap link option. */
#include <stdbool.h>
#include <stdint.h>

#include "hardware/structs/usb.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "settings.h"
#include "tusb.h"
#include "usb_drivers.h"
#include "usb_session.h"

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

/* The host may send CLEAR_FEATURE(ENDPOINT_HALT) for an endpoint that is not
 * halted (macOS does after every port reset). The pinned TinyUSB then marks
 * the endpoint idle although its buffer is still armed, the class driver
 * (MSC) queues the next transfer, and the RP2040 port panics with "ep XX was
 * already available", which hangs core 0 and drops the device. Drop such an
 * armed buffer before TinyUSB clears the halt; the linker routes TinyUSB's
 * calls here (--wrap=dcd_edpt_clear_stall). */
void __real_dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr);
void __wrap_dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
    uint8_t num = ep_addr & 0x7f;
    bool restart = false;
    if (num) {
        bool in = ep_addr & 0x80;
        io_rw_32 *ctrl = in ? &usb_dpram->ep_buf_ctrl[num].in : &usb_dpram->ep_buf_ctrl[num].out;
        uint32_t irq = save_and_disable_interrupts();
        uint32_t state = *ctrl;
        bool halted = state & USB_BUF_CTRL_STALL;
        bool armed = state & (USB_BUF_CTRL_AVAIL | (USB_BUF_CTRL_AVAIL << 16));
        if (!halted && armed) {
            uint32_t bit = 1u << (2 * num + (in ? 0 : 1));
            hw_set_bits(&usb_hw->abort, bit);
            for (int i = 0; i < 1000 && !(usb_hw->abort_done & bit); i++)
                tight_loop_contents();
            *ctrl = 0;
            usb_hw->abort_done = bit; /* write 1 to clear */
            hw_clear_bits(&usb_hw->abort, bit);
        }
        restore_interrupts(irq);
        /* MSC and MCA recover in their class drivers. CDC ignores the
         * standard endpoint request, so schedule recovery after TinyUSB
         * clears its endpoint-busy flag. */
        if ((halted || armed) && usb_session_get_mode() != USB_MODE_MCA) {
            restart = ep_addr == CDC_EP_OUT || ep_addr == CDC_EP_IN;
#if WITH_DEVLINK
            if (usb_session_get_mode() == USB_MODE_DEVLINK)
                restart |= ep_addr == DEVLINK_EP_OUT || ep_addr == DEVLINK_EP_IN;
#endif
        }
    }
    __real_dcd_edpt_clear_stall(rhport, ep_addr);
    if (restart)
        usbd_defer_func(restart_cdc_transfer, (void *)(uintptr_t)ep_addr, false);
}
