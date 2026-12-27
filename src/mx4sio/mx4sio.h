#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * MX4SIO mode: sd2psx emulates an MX4SIO adapter (an SD card in SPI mode on
 * the PS2 memory card port) backed by the raw sectors of its own microSD
 * card. No memory card functionality is active in this mode.
 *
 * Ported from FlipperMCE SDGecko Mode (src/gc/mx4sio), which emulates the
 * same card on GameCube EXI. The SD protocol, prefetch, write hand-off and
 * lifecycle are FlipperMCE's; only the bus side follows the PS2 SIO2 timing
 * used by the PS2SDK mx4sio_bd driver (see mx4sio_card.c).
 *
 * This is the card layer. Switching between memory card mode and MX4SIO
 * mode (settings, filesystem, GUI) is done by main.c.
 */

/*
 * Core 0. The SD card must be initialised and its filesystem unmounted:
 * the PS2 owns the raw sectors from now on. Prepares the emulated card and
 * starts Core 1, which reports the card as inserted (ACK low). Core 1,
 * three state machines on PIO0 and two DMA channels must be free.
 * Returns false if the SD card cannot be used.
 */
bool mx4sio_start(void);

/*
 * Core 0. Lets a block write in progress finish, then stops Core 1 (it
 * reports the card as removed first) and releases PIO and DMA again.
 */
void mx4sio_stop(void);

/* Core 0: service writes, prefetch and debug output while running. */
void mx4sio_task(void);

/* Core 0: between mx4sio_start() and mx4sio_stop() */
bool mx4sio_is_running(void);

/*
 * Exit command, sent by the PS2 like any SD command (SEL asserted, 6 bytes,
 * MSB first), works in any card state:
 *
 *   0x7E 0x53 0x44 0x32 0x50 0x41      CMD62, argument "SD2P", CRC7
 *
 * The card answers R1 = 0x00 (0x01 before initialisation); sd2psx then
 * switches back to memory card mode. CMD62 is reserved for manufacturers;
 * mx4sio_bd never sends it, and a real card answers "illegal command". Any
 * other argument is rejected the same way. FlipperMCE uses the same command
 * with the argument "FMMC".
 */
#define SDGECKO_EXIT_CMD 62u
#define SDGECKO_EXIT_ARG 0x53443250u /* "SD2P" */

/* Core 0: true once the host sent the exit command (cleared by start). */
bool mx4sio_exit_requested(void);

/* Card presence line (ACK) released: the device reads as removed until
 * mx4sio_start(). mx4sio_stop() leaves it released again. */
void mx4sio_report_removed(void);

typedef struct {
    uint32_t sectors;        /* emulated capacity in 512-byte sectors */
    uint32_t blocks_read;
    uint32_t blocks_written;
    uint32_t write_errors;
} mx4sio_status_t;

/* Core 0: counters for the display, valid while running */
void mx4sio_get_status(mx4sio_status_t *status);
