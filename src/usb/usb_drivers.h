#pragma once

/* Application class drivers registered with TinyUSB by usb_session.c. */

#include "device/usbd.h"
#include "device/usbd_pvt.h"

/* CDC bulk endpoints shared by the descriptors and the halt recovery. */
#define CDC_EP_OUT 0x02
#define CDC_EP_IN  0x82
#if WITH_DEVLINK
#define DEVLINK_EP_OUT 0x05
#define DEVLINK_EP_IN  0x85
#endif

usbd_class_driver_t const *mca_device_driver(void);
usbd_class_driver_t const *usb_reset_itf_driver(void);
