#pragma once

#include <stdint.h>

typedef volatile uint32_t io_rw_32;

#define USB_BUF_CTRL_AVAIL 0x400
#define USB_BUF_CTRL_STALL 0x800

typedef struct {
    volatile uint8_t setup_packet[8];
    struct {
        io_rw_32 in, out;
    } ep_buf_ctrl[16];
} usb_device_dpram_t;

typedef struct {
    io_rw_32 abort, abort_done;
} usb_hw_t;

/* Provided by the test: where the "controller" stores the SETUP packet. */
extern usb_device_dpram_t *const usb_dpram;
extern usb_hw_t *const usb_hw;

static inline void hw_set_bits(io_rw_32 *reg, uint32_t bits) { *reg |= bits; }
static inline void hw_clear_bits(io_rw_32 *reg, uint32_t bits) { *reg &= ~bits; }
