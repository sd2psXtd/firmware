#include "mca_device.h"
#include "settings.h"

#include <string.h>

#include "pico/stdio_usb/reset_interface.h"
#include "pico/unique_id.h"
#include "tusb.h"

#define MCA_VID 0x054c
#define MCA_PID 0x02ea
#define PICO_VID 0x2e8a
#define PICO_CDC_PID 0x000a

#define MCA_EP_IN  0x81
#define MCA_EP_OUT 0x02
#define MCA_EP_INT 0x83

#define CDC_EP_NOTIF 0x81
#define CDC_EP_OUT   0x02
#define CDC_EP_IN    0x82

#if WITH_DEVLINK
/* DevLink Mode: the data port, next to the command port */
#define DEVLINK_EP_NOTIF 0x84
#define DEVLINK_EP_OUT   0x05
#define DEVLINK_EP_IN    0x85
#endif

static tusb_desc_device_t const desc_pico_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64,
    .idVendor = PICO_VID,
    .idProduct = PICO_CDC_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

/* Separate PID avoids hosts caching the CDC-only configuration. */
static tusb_desc_device_t const desc_storage_device = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200, .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON, .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64, .idVendor = PICO_VID, .idProduct = 0x000b,
    .bcdDevice = 0x0100, .iManufacturer = 1, .iProduct = 2,
    .iSerialNumber = 3, .bNumConfigurations = 1,
};

#if WITH_DEVLINK
/* DevLink Mode uses the board's CDC PID with a distinct device revision and
   serial suffix, so hosts keep its two serial ports apart from the normal
   profile's single port. */
static tusb_desc_device_t const desc_devlink_device = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200, .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON, .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64, .idVendor = PICO_VID, .idProduct = PICO_CDC_PID,
    .bcdDevice = 0x0101, .iManufacturer = 1, .iProduct = 2,
    .iSerialNumber = 3, .bNumConfigurations = 1,
};
#endif

static tusb_desc_device_t const desc_mca_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0110,
    .bDeviceClass = TUSB_CLASS_VENDOR_SPECIFIC,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0xff,
    .bMaxPacketSize0 = 64,
    .idVendor = MCA_VID,
    .idProduct = MCA_PID,
    .bcdDevice = 0x0100,
    .bNumConfigurations = 1,
};

uint8_t const *tud_descriptor_device_cb(void) {
    if (usb_session_get_mode() == USB_MODE_MASS) return (uint8_t const *)&desc_storage_device;
#if WITH_DEVLINK
    if (usb_session_get_mode() == USB_MODE_DEVLINK) return (uint8_t const *)&desc_devlink_device;
#endif
    return (uint8_t const *)(mca_device_profile_is_mca() ? &desc_mca_device : &desc_pico_device);
}

enum {
    ITF_CDC = 0,
    ITF_CDC_DATA,
    ITF_RESET,
    ITF_PICO_TOTAL,
    ITF_MCA = 0,
};

#define MCA_DESC_LEN (9 + 7 + 7 + 7)
#define MCA_TOTAL_LEN (TUD_CONFIG_DESC_LEN + MCA_DESC_LEN)
#define PICO_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + 9)

#define MCA_INTERFACE_DESCRIPTOR \
    9, TUSB_DESC_INTERFACE, ITF_MCA, 0, 3, 0xff, 0x00, 0xff, 0, \
    7, TUSB_DESC_ENDPOINT, MCA_EP_IN,  TUSB_XFER_BULK,      U16_TO_U8S_LE(64), 0, \
    7, TUSB_DESC_ENDPOINT, MCA_EP_OUT, TUSB_XFER_BULK,      U16_TO_U8S_LE(64), 0, \
    7, TUSB_DESC_ENDPOINT, MCA_EP_INT, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(1), 100

static uint8_t const desc_mca[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, MCA_TOTAL_LEN, 0x00, 200),
    MCA_INTERFACE_DESCRIPTOR,
};

static uint8_t const desc_pico[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_PICO_TOTAL, 0, PICO_TOTAL_LEN, 0x00, 250),
    TUD_CDC_DESCRIPTOR(ITF_CDC, 4, CDC_EP_NOTIF, 8, CDC_EP_OUT, CDC_EP_IN, 64),
    9, TUSB_DESC_INTERFACE, ITF_RESET, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC,
        RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, 5,
};

#define STORAGE_TOTAL_LEN (PICO_TOTAL_LEN + TUD_MSC_DESC_LEN)
static uint8_t const desc_storage[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_PICO_TOTAL + 1, 0, STORAGE_TOTAL_LEN, 0x00, 250),
    TUD_CDC_DESCRIPTOR(ITF_CDC, 4, CDC_EP_NOTIF, 8, CDC_EP_OUT, CDC_EP_IN, 64),
    9, TUSB_DESC_INTERFACE, ITF_RESET, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC,
        RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, 5,
    TUD_MSC_DESCRIPTOR(ITF_PICO_TOTAL, 0, 0x03, 0x83, 64),
};

#if WITH_DEVLINK
/* Command port and picotool reset as usual, plus the DevLink data port
   (interfaces ITF_PICO_TOTAL and ITF_PICO_TOTAL + 1, CDC instance 1). */
#define DEVLINK_TOTAL_LEN (PICO_TOTAL_LEN + TUD_CDC_DESC_LEN)
static uint8_t const desc_devlink[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_PICO_TOTAL + 2, 0, DEVLINK_TOTAL_LEN, 0x00, 250),
    TUD_CDC_DESCRIPTOR(ITF_CDC, 4, CDC_EP_NOTIF, 8, CDC_EP_OUT, CDC_EP_IN, 64),
    9, TUSB_DESC_INTERFACE, ITF_RESET, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC,
        RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, 5,
    TUD_CDC_DESCRIPTOR(ITF_PICO_TOTAL, 6, DEVLINK_EP_NOTIF, 8, DEVLINK_EP_OUT, DEVLINK_EP_IN, 64),
};
#endif

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    if (usb_session_get_mode() == USB_MODE_MASS) return desc_storage;
#if WITH_DEVLINK
    if (usb_session_get_mode() == USB_MODE_DEVLINK) return desc_devlink;
#endif
    return mca_device_profile_is_mca() ? desc_mca : desc_pico;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t desc[20];
    static char serial[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];
    static char const *const strings[] = {
        NULL, "Raspberry Pi", "Pico", serial, "Board CDC", "Reset",
#if WITH_DEVLINK
        "PSX DevLink",
#endif
    };
#if WITH_DEVLINK
    static char devlink_serial[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + sizeof("-DL")];
#endif
    uint8_t len = 0;

    if (index == 0) {
        desc[0] = (TUSB_DESC_STRING << 8) | 4;
        desc[1] = 0x0409;
        return desc;
    }
    if (mca_device_profile_is_mca() || index >= sizeof(strings) / sizeof(strings[0]))
        return NULL;
    if (!serial[0])
        pico_get_unique_board_id_string(serial, sizeof(serial));

    char const *str = strings[index];
#if WITH_DEVLINK
    if (usb_session_get_mode() == USB_MODE_DEVLINK) {
        if (index == 2)
            str = "PSX DevLink";
        else if (index == 3) {
            if (!devlink_serial[0]) {
                pico_get_unique_board_id_string(devlink_serial, sizeof(serial));
                memcpy(devlink_serial + sizeof(serial) - 1, "-DL", sizeof("-DL"));
            }
            str = devlink_serial;
        }
    }
#endif
    while (len < 19 && str[len]) {
        desc[1 + len] = (uint8_t)str[len];
        ++len;
    }
    desc[0] = (TUSB_DESC_STRING << 8) | (2 * len + 2);
    return desc;
}
