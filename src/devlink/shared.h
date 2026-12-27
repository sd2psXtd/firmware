#ifndef DEVLINK_SHARED_H
#define DEVLINK_SHARED_H

#include "bigmem.h"

/*
 * DevLink Mode emulates no memory card, so its large buffers borrow the card
 * buffers instead of taking RAM of their own: bigmem (the PS2 dirty map,
 * 34 KiB) on PSRAM builds, the PS1 card buffer (128 KiB) otherwise.
 * Layout: bridge queues, then (builds without PSRAM) the console backlog.
 * dl_bridge_release() zeroes the area again when DevLink Mode ends, so the
 * card modes find it as after boot.
 */
#if WITH_PSRAM
#define DL_SHARED ((uint8_t *)(void *)&bigmem)
#define DL_SHARED_SIZE sizeof(bigmem_t)
#else
#define DL_SHARED ((uint8_t *)cache)
#define DL_SHARED_SIZE (128u * 1024u)
#endif
#define DL_SHARED_BRIDGE_SIZE (16u * 1024u)
#define DL_SHARED_BACKLOG_OFFSET DL_SHARED_BRIDGE_SIZE
#define DL_SHARED_USED (DL_SHARED_BRIDGE_SIZE + 8u * 1024u)

_Static_assert(DL_SHARED_USED <= DL_SHARED_SIZE, "DevLink shared buffer too small");

#endif
