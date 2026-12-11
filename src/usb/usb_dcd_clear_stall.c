/* Workaround for host endpoint-halt clears on armed endpoints (see below).
 * Built only into the firmware target, next to its --wrap link option. */
#include <stdbool.h>
#include <stdint.h>

#include "hardware/structs/usb.h"
#include "hardware/sync.h"
#include "pico/platform.h"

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
    if (num) {
        bool in = ep_addr & 0x80;
        io_rw_32 *ctrl = in ? &usb_dpram->ep_buf_ctrl[num].in : &usb_dpram->ep_buf_ctrl[num].out;
        uint32_t irq = save_and_disable_interrupts();
        if (!(*ctrl & USB_BUF_CTRL_STALL) && (*ctrl & (USB_BUF_CTRL_AVAIL | (USB_BUF_CTRL_AVAIL << 16)))) {
            uint32_t bit = 1u << (2 * num + (in ? 0 : 1));
            hw_set_bits(&usb_hw->abort, bit);
            for (int i = 0; i < 1000 && !(usb_hw->abort_done & bit); i++)
                tight_loop_contents();
            *ctrl = 0;
            usb_hw->abort_done = bit; /* write 1 to clear */
            hw_clear_bits(&usb_hw->abort, bit);
        }
        restore_interrupts(irq);
    }
    __real_dcd_edpt_clear_stall(rhport, ep_addr);
}
