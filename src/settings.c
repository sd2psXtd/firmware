#include "settings.h"

#include <stdio.h>
#include <string.h>

#include "debug.h"
#include "pico/multicore.h"
#include "sd.h"
#include "wear_leveling/wear_leveling.h"

#include "ini.h"

/* NOTE: for any change to the layout/size of this structure (that gets shipped to users),
   ensure to increase the version magic below -- this will trigger setting reset on next boot */
typedef struct {
    uint32_t version_magic;
    uint16_t ps1_card;
    uint16_t ps2_card;
    uint8_t ps1_channel;
    uint8_t ps2_channel;
    uint8_t ps1_boot_channel;
    uint8_t ps2_boot_channel;
    uint8_t ps1_flags; // TODO: single bit options: freepsxboot, pocketstation, freepsxboot slot
    // TODO: more ps1 settings: model for freepsxboot
    uint8_t ps2_flags; // TODO: single bit options: autoboot
    uint8_t sys_flags; // TODO: single bit options: whether ps1 or ps2 mode, etc
    uint8_t display_timeout; // display - auto off, in seconds, 0 - off
    uint8_t display_contrast; // display - contrast, 0-255
    uint8_t display_vcomh; // display - vcomh, valid values are 0x00, 0x20, 0x30 and 0x40
    uint8_t ps2_cardsize;
    // TODO: how do we store last used channel for cards that use autodetecting w/ gameid?
    uint8_t ps2_variant; // Variant for keys
    uint8_t ps1_maxcardidx;    //1-255
    uint8_t ps2_maxcardidx;    //1-255
    uint8_t ps1_maxchannels;    //1-255
    uint8_t ps2_maxchannels;    //1-255
} settings_t;

typedef struct {
    uint8_t ps2_flags;
    uint8_t ps1_flags;
    uint8_t sys_flags;
    uint8_t ps2_cardsize;
    uint8_t ps2_variant; // Variant for keys
    uint8_t ps1_maxcardidx;
    uint8_t ps2_maxcardidx;
    uint8_t ps1_maxchannels;
    uint8_t ps2_maxchannels;
} serialized_settings_t;

#define SETTINGS_UPDATE_FIELD(field) settings_update_part(&settings.field, sizeof(settings.field))

#define SETTINGS_VERSION_MAGIC              (0xAACD0008)
#define SETTINGS_PS1_FLAGS_AUTOBOOT         (0b0000001)
#define SETTINGS_PS1_FLAGS_GAME_ID          (0b0000010)
#define SETTINGS_PS1_FLAGS_CTRL_COMBO       (0b0000100)
#define SETTINGS_PS2_FLAGS_AUTOBOOT         (0b0000001)
#define SETTINGS_PS2_FLAGS_GAME_ID          (0b0000010)
#define SETTINGS_SYS_FLAGS_PS2_MODE         (0b0000001)
#define SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY  (0b0000010)
#define SETTINGS_SYS_FLAGS_MCA_ENABLED      (0b0000100)
#define SETTINGS_SYS_FLAGS_DIM_SHIFT        3
#define SETTINGS_SYS_FLAGS_DIM_MASK         (3u << SETTINGS_SYS_FLAGS_DIM_SHIFT)
#define SETTINGS_SYS_FLAGS_TAP_SWITCHES_CARD (1u << 5)
#define SETTINGS_SYS_FLAGS_DEVLINK           (1u << 6)
/* Bit 7 held a separate DevLink bus; DevLink now uses the Boot Mode's bus. */
#define SETTINGS_SYS_FLAGS_BOOT_MODE        SETTINGS_SYS_FLAGS_PS2_MODE
/* At most one is set: PS3 or DevLink; neither selects Normal. */
#define SETTINGS_SYS_FLAGS_USB_MODE         (SETTINGS_SYS_FLAGS_MCA_ENABLED | SETTINGS_SYS_FLAGS_DEVLINK)
#define SETTINGS_SYS_FLAGS_FLASH_ONLY       (SETTINGS_SYS_FLAGS_DIM_MASK | SETTINGS_SYS_FLAGS_TAP_SWITCHES_CARD)

/* Zero in existing settings selects the 20-second default. */
static const uint8_t display_dim_delays[] = {20, 0, 10, 60};

_Static_assert(sizeof(settings_t) == 24, "unexpected padding in the settings structure");

/* Kept apart from settings_t, so older firmware ignores it and its layout
   needs no version magic: what settings.ini held at the last sync, and the
   mode bits chosen without a card since. Without it (first boot, or older
   firmware wrote the settings) flash counts as in sync, as before. */
typedef struct {
    uint8_t magic;
    uint8_t pinned_sys_flags;
    serialized_settings_t synced;
} settings_sync_record_t;

#define SETTINGS_SYNC_OFFSET 32U
#define SETTINGS_SYNC_MAGIC  0x5AU
_Static_assert(SETTINGS_SYNC_OFFSET >= sizeof(settings_t), "sync record overlaps the settings");
/* The record last written to flash; writes are skipped while it is unchanged. */
static settings_sync_record_t stored_sync;

#if WITH_MX4SIO
/* Separate flash-only boot preference. Bit 7 in older settings records may
 * still contain the former DevLink bus selection. */
#define SETTINGS_MX4SIO_OFFSET 48U
#define SETTINGS_MX4SIO_TAG 0x4D583453u
_Static_assert(SETTINGS_MX4SIO_OFFSET >= SETTINGS_SYNC_OFFSET + sizeof(settings_sync_record_t),
               "MX4SIO preference overlaps the sync record");
_Static_assert(SETTINGS_MX4SIO_OFFSET + sizeof(uint32_t) <= WEAR_LEVELING_LOGICAL_SIZE,
               "MX4SIO preference exceeds the settings storage");
static bool mx4sio_requested;
static bool mx4sio_saved;
#endif

static settings_t settings;
/* The settings.ini values as of the last read or write; flash at boot. */
static serialized_settings_t serialized_settings;
static int tempmode;
static int temp_usb_mode;
/* Modes picked without a card, even unchanged: they override settings.ini. */
static uint8_t mode_selected_without_sd;
static const char settings_path[] = "/.sd2psx/settings.ini";
static const char settings_journal_path[] = "/.sd2psx/settings.txn";

/* A complete pending write lives on the same volume as its INI. */
typedef struct {
    uint32_t checksum;
    serialized_settings_t values;
    uint8_t reserved[3];
} settings_journal_t;
_Static_assert(sizeof(settings_journal_t) == 16, "unexpected settings journal layout");

static void settings_update_part(void *settings_ptr, uint32_t sz);
static void settings_store_sync(void);
static void settings_serialize(bool force);

static serialized_settings_t settings_capture(void) {
    return (serialized_settings_t){
        .ps2_flags = settings.ps2_flags,
        .ps1_flags = settings.ps1_flags,
        .sys_flags = settings.sys_flags,
        .ps2_cardsize = settings.ps2_cardsize,
        .ps2_variant = settings.ps2_variant,
        .ps1_maxcardidx = settings.ps1_maxcardidx,
        .ps2_maxcardidx = settings.ps2_maxcardidx,
        .ps1_maxchannels = settings.ps1_maxchannels,
        .ps2_maxchannels = settings.ps2_maxchannels,
    };
}

static void settings_apply(const serialized_settings_t *values) {
    settings.ps2_flags = values->ps2_flags;
    settings.ps1_flags = values->ps1_flags;
    settings.sys_flags = values->sys_flags;
    settings.ps2_cardsize = values->ps2_cardsize;
    settings.ps2_variant = values->ps2_variant;
    settings.ps1_maxcardidx = values->ps1_maxcardidx;
    settings.ps2_maxcardidx = values->ps2_maxcardidx;
    settings.ps1_maxchannels = values->ps1_maxchannels;
    settings.ps2_maxchannels = values->ps2_maxchannels;
}

static bool settings_ini_equal(const serialized_settings_t *a, const serialized_settings_t *b) {
    return a->ps2_flags == b->ps2_flags && a->ps1_flags == b->ps1_flags &&
           ((a->sys_flags ^ b->sys_flags) & ~SETTINGS_SYS_FLAGS_FLASH_ONLY) == 0 &&
           a->ps2_cardsize == b->ps2_cardsize && a->ps2_variant == b->ps2_variant &&
           a->ps1_maxcardidx == b->ps1_maxcardidx && a->ps2_maxcardidx == b->ps2_maxcardidx &&
           a->ps1_maxchannels == b->ps1_maxchannels && a->ps2_maxchannels == b->ps2_maxchannels;
}

/* Values changed since settings.ini was last in sync were changed without a
   card: they keep their flash value over the file's. Flag bytes merge per bit. */
static void settings_keep_unsynced(serialized_settings_t *loaded, const serialized_settings_t *current) {
    const serialized_settings_t *synced = &serialized_settings;
    #define KEEP_BITS(field, extra) do { \
        uint8_t keep = (uint8_t)((current->field ^ synced->field) | (extra)); \
        loaded->field = (uint8_t)((loaded->field & ~keep) | (current->field & keep)); \
    } while (0)
    #define KEEP_VALUE(field) do { \
        if (current->field != synced->field) \
            loaded->field = current->field; \
    } while (0)
    KEEP_BITS(ps2_flags, 0);
    KEEP_BITS(ps1_flags, 0);
    KEEP_BITS(sys_flags, mode_selected_without_sd);
    KEEP_VALUE(ps2_cardsize);
    KEEP_VALUE(ps2_variant);
    KEEP_VALUE(ps1_maxcardidx);
    KEEP_VALUE(ps2_maxcardidx);
    KEEP_VALUE(ps1_maxchannels);
    KEEP_VALUE(ps2_maxchannels);
    #undef KEEP_BITS
    #undef KEEP_VALUE
}

static int parse_card_configuration(void *user, const char *section, const char *name, const char *value) {
    serialized_settings_t* _s = user;

    #define MATCH(s, n) strcmp(section, s) == 0 && strcmp(name, n) == 0
    #define DIFFERS(v, s) ((strcmp(v, "ON") == 0) != s)
    if (MATCH("PS1", "Autoboot")
        && DIFFERS(value, ((_s->ps1_flags & SETTINGS_PS1_FLAGS_AUTOBOOT) > 0))) {
        _s->ps1_flags ^= SETTINGS_PS1_FLAGS_AUTOBOOT;
    } else if (MATCH("PS1", "GameID")
        && DIFFERS(value, ((_s->ps1_flags & SETTINGS_PS1_FLAGS_GAME_ID) > 0))) {
        _s->ps1_flags ^= SETTINGS_PS1_FLAGS_GAME_ID;
    } else if (MATCH("PS1", "EnableControllerCombo")
        && DIFFERS(value, ((_s->ps1_flags & SETTINGS_PS1_FLAGS_CTRL_COMBO) > 0))) {
        _s->ps1_flags ^= SETTINGS_PS1_FLAGS_CTRL_COMBO;
    } else if (MATCH("PS1", "MaxCardIdx")) {
         int maxcard = atoi(value);
         if (maxcard > 255)
             _s->ps1_maxcardidx = 255;
         else if (maxcard > 0)
             _s->ps1_maxcardidx = maxcard;
    } else if (MATCH("PS2", "MaxCardIdx")) {
         int maxcard = atoi(value);
         if (maxcard > 255)
             _s->ps2_maxcardidx = 255;
         else if (maxcard > 0)
            _s->ps2_maxcardidx = maxcard;
    } else if (MATCH("PS1", "MaxChannels")) {
        int maxchannels = atoi(value);
        if (maxchannels > 255)
            _s->ps1_maxchannels = 255;
        else if (maxchannels > 0)
            _s->ps1_maxchannels = maxchannels;
    } else if (MATCH("PS2", "MaxChannels")) {
        int maxchannels = atoi(value);
        if (maxchannels > 255)
            _s->ps2_maxchannels = 255;
        else if (maxchannels > 0)
            _s->ps2_maxchannels = maxchannels;
    } else if (MATCH("PS2", "Autoboot")
        && DIFFERS(value, ((_s->ps2_flags & SETTINGS_PS2_FLAGS_AUTOBOOT) > 0))) {
        _s->ps2_flags ^= SETTINGS_PS2_FLAGS_AUTOBOOT;
    } else if (MATCH("PS2", "GameID")
        && DIFFERS(value, ((_s->ps2_flags & SETTINGS_PS2_FLAGS_GAME_ID) > 0))) {
        _s->ps2_flags ^= SETTINGS_PS2_FLAGS_GAME_ID;
    } else if (MATCH("PS2", "CardSize")) {
        int size = atoi(value);
        switch (size) {
            case 1:
            case 2:
            case 4:
            case 8:
            case 16:
            case 32:
            case 64:
            case 128:
                _s->ps2_cardsize = size;
                break;
            default:
                break;
        }
    }else if (MATCH("PS2", "Variant")) {
        _s->ps2_variant = PS2_VARIANT_RETAIL;
        if (strcmp(value, "PROTO") == 0) {
            _s->ps2_variant = PS2_VARIANT_PROTO;
        } else if (strcmp(value, "ARCADE") == 0) {
            _s->ps2_variant = PS2_VARIANT_COH;
        } else if (strcmp(value, "CONQUEST") == 0) {
            _s->ps2_variant = PS2_VARIANT_SC2;
        }
    } else if (MATCH("General", "Mode")) {
        if (strcmp(value, "PS1") == 0 || strcmp(value, "PS2") == 0) {
            _s->sys_flags &= ~SETTINGS_SYS_FLAGS_BOOT_MODE;
            if (strcmp(value, "PS2") == 0)
                _s->sys_flags |= SETTINGS_SYS_FLAGS_PS2_MODE;
        }
    } else if (MATCH("General", "USBMode")) {
        uint8_t usb_flags = 0xff;
        if (strcmp(value, "Normal") == 0)
            usb_flags = 0;
        else if (strcmp(value, "PS3") == 0)
            usb_flags = SETTINGS_SYS_FLAGS_MCA_ENABLED;
        else if (strcmp(value, "DevLink") == 0)
            usb_flags = SETTINGS_SYS_FLAGS_DEVLINK;
        if (usb_flags != 0xff)
            _s->sys_flags = (_s->sys_flags & ~SETTINGS_SYS_FLAGS_USB_MODE) | usb_flags;
    } else if (MATCH("General", "FlippedScreen")
        && DIFFERS(value, ((_s->sys_flags & SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY) > 0))) {
        _s->sys_flags ^= SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY;
    } else if (MATCH("General", "MCA")) {
        /* Before USBMode: ON selected PS3, OFF left any other USB mode alone. */
        if (strcmp(value, "ON") == 0)
            _s->sys_flags = (_s->sys_flags & ~SETTINGS_SYS_FLAGS_USB_MODE) | SETTINGS_SYS_FLAGS_MCA_ENABLED;
        else
            _s->sys_flags &= ~SETTINGS_SYS_FLAGS_MCA_ENABLED;
    }
    #undef MATCH
    return 1;
}

static void settings_deserialize(void) {
    int fd = sd_open(settings_path, O_RDONLY);
    if (fd < 0)
        return;

    /* Keys missing from the file keep the current values. */
    serialized_settings_t current = settings_capture();
    serialized_settings_t loaded = current;
    ini_parse_sd_file(fd, parse_card_configuration, &loaded);
    sd_close(fd);

    serialized_settings_t merged = loaded;
    settings_keep_unsynced(&merged, &current);
    /* Keep pins until the merged values have been written successfully. */
    serialized_settings = loaded;
    settings_store_sync();
    if (memcmp(&merged, &current, sizeof(merged))) {
        QPRINTF("Updating settings from ini\n");
        settings_apply(&merged);
        settings_update_part(&settings, sizeof(settings));
    } else {
        settings_serialize(false);
    }
}

/* A short write is retried from the beginning of the file. */
static bool settings_write_line(int fd, const char *line, int length) {
    uint32_t written;
    return length > 0 && length < 256 &&
           sd_write_once(fd, line, (uint32_t)length, &written) == 0 && written == (uint32_t)length;
}

static bool settings_write_ini(const serialized_settings_t *values) {
    int fd = sd_open(settings_path, O_RDWR | O_CREAT | O_TRUNC);
    if (fd >= 0) {
        QPRINTF("Serializing Settings\n");
        bool ok = true;
        char line_buffer[256] = { 0x0 };
        int written = snprintf(line_buffer, 256, "[General]\n");
        ok = ok && settings_write_line(fd, line_buffer, written);
        /* From the flags: a build without DevLink still preserves its selection. */
        uint8_t flags = values->sys_flags;
        written = snprintf(line_buffer, 256, "Mode=%s\nUSBMode=%s\n",
                           flags & SETTINGS_SYS_FLAGS_PS2_MODE ? "PS2" : "PS1",
                           flags & SETTINGS_SYS_FLAGS_MCA_ENABLED ? "PS3" :
                           flags & SETTINGS_SYS_FLAGS_DEVLINK ? "DevLink" : "Normal");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "FlippedScreen=%s\n", (flags & SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "[PS1]\n");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "Autoboot=%s\n", (values->ps1_flags & SETTINGS_PS1_FLAGS_AUTOBOOT) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "GameID=%s\n", (values->ps1_flags & SETTINGS_PS1_FLAGS_GAME_ID) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "EnableControllerCombo=%s\n", (values->ps1_flags & SETTINGS_PS1_FLAGS_CTRL_COMBO) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "MaxCardIdx=%u\n", values->ps1_maxcardidx);
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "MaxChannels=%u\n", values->ps1_maxchannels);
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "[PS2]\n");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "Autoboot=%s\n", (values->ps2_flags & SETTINGS_PS2_FLAGS_AUTOBOOT) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "GameID=%s\n", (values->ps2_flags & SETTINGS_PS2_FLAGS_GAME_ID) ? "ON" : "OFF");
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "CardSize=%u\n", values->ps2_cardsize);
        ok = ok && settings_write_line(fd, line_buffer, written);
        switch (values->ps2_variant) {
            case PS2_VARIANT_PROTO:
                written = snprintf(line_buffer, 256, "Variant=PROTO\n" );
                break;
            case PS2_VARIANT_COH:
                written = snprintf(line_buffer, 256, "Variant=ARCADE\n" );
                break;
            case PS2_VARIANT_SC2:
                written = snprintf(line_buffer, 256, "Variant=CONQUEST\n" );
                break;
            case PS2_VARIANT_RETAIL:
            default:
                written = snprintf(line_buffer, 256, "Variant=RETAIL\n" );
                break;

        }
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "MaxCardIdx=%u\n", values->ps2_maxcardidx);
        ok = ok && settings_write_line(fd, line_buffer, written);
        written = snprintf(line_buffer, 256, "MaxChannels=%u\n", values->ps2_maxchannels);
        ok = ok && settings_write_line(fd, line_buffer, written);

        return sd_close(fd) == 0 && ok;
    }
    return false;
}

static uint32_t settings_journal_checksum(const serialized_settings_t *values) {
    const uint8_t *bytes = (const uint8_t *)values;
    uint32_t checksum = 2166136261u;
    for (size_t i = 0; i < sizeof(*values); ++i)
        checksum = (checksum ^ bytes[i]) * 16777619u;
    return checksum;
}

static bool settings_publish_ini(const serialized_settings_t *values) {
    return settings_write_ini(values) && sd_remove(settings_journal_path) == 0;
}

static bool settings_recover_ini(void) {
    if (!sd_exists(settings_journal_path))
        return true;
    int fd = sd_open(settings_journal_path, O_RDONLY);
    if (fd < 0)
        return false;
    settings_journal_t journal;
    int size = sd_filesize(fd);
    int read = size == (int)sizeof(journal) ? sd_read(fd, &journal, sizeof(journal)) : 0;
    if (sd_close(fd) != 0 || size < 0 || (size == (int)sizeof(journal) && read != size))
        return false;
    if (size != (int)sizeof(journal) || journal.checksum != settings_journal_checksum(&journal.values))
        return true; /* Staging was interrupted before the INI was updated. */
    return settings_publish_ini(&journal.values);
}

static void settings_serialize(bool force) {
    if (!sd_is_initialized())
        return;

    const serialized_settings_t current = settings_capture();
    if (!force && !mode_selected_without_sd &&
        settings_ini_equal(&serialized_settings, &current))
        return;

    if (!sd_exists("/.sd2psx/") && sd_mkdir("/.sd2psx/") != 0)
        return;
    if (!settings_recover_ini())
        return;

    const settings_journal_t journal = {
        .checksum = settings_journal_checksum(&current),
        .values = current,
    };
    int fd = sd_open(settings_journal_path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return;
    uint32_t written;
    bool ok = sd_write_once(fd, &journal, sizeof(journal), &written) == 0 &&
              written == sizeof(journal);
    if (sd_close(fd) == 0 && ok) {
        /* The card now owns this update, even if publishing the INI fails.
         * Otherwise the next card inherits the change as an offline edit. */
        serialized_settings = current;
        mode_selected_without_sd = 0;
        settings_store_sync();
        settings_publish_ini(&current);
    }
}

static void settings_reset(void) {
    memset(&settings, 0, sizeof(settings));
    settings.version_magic = SETTINGS_VERSION_MAGIC;
    settings.display_timeout = 0; // off
    settings.display_contrast = 255; // 100%
    settings.display_vcomh = 0x30; // 0.83 x VCC
    settings.ps1_flags = SETTINGS_PS1_FLAGS_GAME_ID | SETTINGS_PS1_FLAGS_CTRL_COMBO;
    settings.ps2_flags = SETTINGS_PS2_FLAGS_GAME_ID;
    settings.ps2_cardsize = 8;
    settings.ps2_variant = PS2_VARIANT_RETAIL;
    settings.ps1_maxcardidx = 0; //unlimited UINT16_MAX
    settings.ps2_maxcardidx = 0;
    settings.ps1_maxchannels = 8; // 8 channel
    settings.ps2_maxchannels = 8; // 8 channel
    if (wear_leveling_write(0, &settings, sizeof(settings)) == WEAR_LEVELING_FAILED)
        fatal(ERR_SETTINGS, "failed to reset settings");
}

void settings_prepare_session(void) {
    int usb_mode = settings_get_usb_mode(true);
    /* DevLink runs without a card; every other mode stops until one mounts. */
    if (!sd_is_initialized())
        sd_init(usb_mode != USB_MODE_DEVLINK);
    if (usb_mode == USB_MODE_MASS || !sd_is_initialized())
        return;
    if (!settings_recover_ini())
        return;
    if (sd_exists(settings_path))
        settings_deserialize();
    else
        settings_serialize(true);
}

void settings_init(void) {
    mode_selected_without_sd = 0;
    QPRINTF("Settings - init\n");
    if (wear_leveling_init() == WEAR_LEVELING_FAILED) {
        QPRINTF("failed to init wear leveling, reset settings\n");
        settings_reset();

        if (wear_leveling_init() == WEAR_LEVELING_FAILED)
            fatal(ERR_SETTINGS, "cannot init eeprom emu");
    }

    wear_leveling_read(0, &settings, sizeof(settings));

    bool reset = settings.version_magic != SETTINGS_VERSION_MAGIC;
    if (reset) {
        QPRINTF("version magic mismatch, reset settings\n");
        settings_reset();
    }

#if WITH_MX4SIO
    uint32_t mx4sio_record = 0;
    wear_leveling_read(SETTINGS_MX4SIO_OFFSET, &mx4sio_record, sizeof(mx4sio_record));
    mx4sio_saved = mx4sio_record == SETTINGS_MX4SIO_TAG;
    mx4sio_requested = !reset && mx4sio_saved;
    if (reset)
        settings_save_mx4sio();
#endif

    tempmode = settings_get_mode(false);
    temp_usb_mode = USB_MODE_UART;
    settings_sync_record_t record;
    wear_leveling_read(SETTINGS_SYNC_OFFSET, &record, sizeof(record));
    if (!reset && record.magic == SETTINGS_SYNC_MAGIC) {
        stored_sync = record;
        serialized_settings = record.synced;
        /* RC1/RC2 also used bit 7 for a dirty flag with no volume identity. */
        mode_selected_without_sd = record.pinned_sys_flags &
                                   (SETTINGS_SYS_FLAGS_BOOT_MODE | SETTINGS_SYS_FLAGS_USB_MODE);
    } else {
        /* Assume settings.ini matches flash until a card says otherwise. */
        serialized_settings = settings_capture();
        memset(&stored_sync, 0, sizeof(stored_sync));
        settings_store_sync();
    }
}

static void settings_flash_write(uint32_t offset, const void *data, size_t size) {
    if (multicore_lockout_victim_is_initialized(1))
       multicore_lockout_start_blocking();
    wear_leveling_write(offset, data, size);
    if (multicore_lockout_victim_is_initialized(1))
        multicore_lockout_end_blocking();
}

#if WITH_MX4SIO
bool settings_get_mx4sio(void) {
    return mx4sio_requested;
}

void settings_set_mx4sio(bool enabled) {
    mx4sio_requested = enabled;
}

void settings_save_mx4sio(void) {
    if (mx4sio_saved == mx4sio_requested)
        return;
    const uint32_t record = mx4sio_requested ? SETTINGS_MX4SIO_TAG : 0;
    if (wear_leveling_write(SETTINGS_MX4SIO_OFFSET, &record, sizeof(record)) == WEAR_LEVELING_FAILED)
        fatal(ERR_SETTINGS, "failed to save MX4SIO preference");
    mx4sio_saved = mx4sio_requested;
}
#endif

static void settings_store_sync(void) {
    settings_sync_record_t record = {
        .magic = SETTINGS_SYNC_MAGIC,
        .pinned_sys_flags = mode_selected_without_sd,
        .synced = serialized_settings,
    };
    if (memcmp(&record, &stored_sync, sizeof(record)) != 0) {
        settings_flash_write(SETTINGS_SYNC_OFFSET, &record, sizeof(record));
        stored_sync = record;
    }
}

static void settings_update_part(void *settings_ptr, uint32_t sz) {
    settings_flash_write((uint32_t)((uint8_t*)settings_ptr - (uint8_t*)&settings), settings_ptr, sz);
    settings_serialize(false);
    /* Without a card, serializing stops early: keep any new pin anyway. */
    settings_store_sync();
}


int settings_get_ps2_card(void) {
    if (settings.ps2_card < IDX_MIN)
        return IDX_MIN;
    else if ((settings.ps2_card > settings.ps2_maxcardidx) && (settings.ps2_maxcardidx > 0))
        return settings.ps2_maxcardidx;
    return settings.ps2_card;
}

int settings_get_ps2_channel(void) {
    if (settings.ps2_channel < CHAN_MIN)
        return CHAN_MIN;
    return settings.ps2_channel;
}

int settings_get_ps2_boot_channel(void) {
    if (settings.ps2_boot_channel < CHAN_MIN)
        return CHAN_MIN;
    return settings.ps2_boot_channel;
}

uint8_t settings_get_ps2_cardsize(void) {
    return settings.ps2_cardsize;
}

int settings_get_ps2_variant(void) {
    return settings.ps2_variant;
}

uint8_t settings_get_ps1_maxcardidx(void) {
    return settings.ps1_maxcardidx;
}

uint8_t settings_get_ps1_maxchannels(void) {
    return settings.ps1_maxchannels;
}

uint8_t settings_get_ps2_maxcardidx(void) {
    return settings.ps2_maxcardidx;
}

uint8_t settings_get_ps2_maxchannels(void) {
    return settings.ps2_maxchannels;
}

void settings_set_ps2_card(int card) {
    if (card != settings.ps2_card) {
        settings.ps2_card = card;
        SETTINGS_UPDATE_FIELD(ps2_card);
    }
}

void settings_set_ps2_channel(int chan) {
    if (chan != settings.ps2_channel) {
        settings.ps2_channel = chan;
        SETTINGS_UPDATE_FIELD(ps2_channel);
    }
}

void settings_set_ps2_boot_channel(int chan) {
    if (chan != settings.ps2_boot_channel) {
        settings.ps2_boot_channel = chan;
        SETTINGS_UPDATE_FIELD(ps2_boot_channel);
    }
}

void settings_set_ps2_cardsize(uint8_t size) {
    if (size != settings.ps2_cardsize) {
        settings.ps2_cardsize = size;
        SETTINGS_UPDATE_FIELD(ps2_cardsize);
    }
}

void settings_set_ps2_variant(int x) {
    if (settings.ps2_variant != x) {
        settings.ps2_variant = x;
        SETTINGS_UPDATE_FIELD(ps2_variant);
    }
}

void settings_set_ps1_maxcardidx(uint8_t x) {
    if (settings.ps1_maxcardidx != x) {
        settings.ps1_maxcardidx = x;
        SETTINGS_UPDATE_FIELD(ps1_maxcardidx);
    }
}

void settings_set_ps1_maxchannels(uint8_t x) {
    if (settings.ps1_maxchannels != x) {
        settings.ps1_maxchannels = x;
        SETTINGS_UPDATE_FIELD(ps1_maxchannels);
    }
}

void settings_set_ps2_maxcardidx(uint8_t x) {
    if (settings.ps2_maxcardidx != x) {
        settings.ps2_maxcardidx = x;
        SETTINGS_UPDATE_FIELD(ps2_maxcardidx);
    }
}

void settings_set_ps2_maxchannels(uint8_t x) {
    if (settings.ps2_maxchannels != x) {
        settings.ps2_maxchannels = x;
        SETTINGS_UPDATE_FIELD(ps2_maxchannels);
    }
}
int settings_get_ps1_card(void) {
    if (settings.ps1_card < IDX_MIN)
        return IDX_MIN;
    else if ((settings.ps1_card > settings.ps1_maxcardidx) && (settings.ps1_maxcardidx > 0))
        return settings.ps1_maxcardidx;
    return settings.ps1_card;
}

int settings_get_ps1_channel(void) {
    if (settings.ps1_channel < CHAN_MIN)
        return CHAN_MIN;
    return settings.ps1_channel;
}

int settings_get_ps1_boot_channel(void) {
    if (settings.ps1_boot_channel < CHAN_MIN)
        return CHAN_MIN;
    return settings.ps1_boot_channel;
}

void settings_set_ps1_card(int card) {
    if (card != settings.ps1_card) {
        settings.ps1_card = card;
        SETTINGS_UPDATE_FIELD(ps1_card);
    }
}

void settings_set_ps1_channel(int chan) {
    if (chan != settings.ps1_channel) {
        settings.ps1_channel = chan;
        SETTINGS_UPDATE_FIELD(ps1_channel);
    }
}

void settings_set_ps1_boot_channel(int chan) {
    if (chan != settings.ps1_boot_channel) {
        settings.ps1_boot_channel = chan;
        SETTINGS_UPDATE_FIELD(ps1_boot_channel);
    }
}

int settings_get_mode(bool current) {
    if (current && tempmode == MODE_TEMP_PS1)
        return MODE_PS1;
    return (settings.sys_flags & SETTINGS_SYS_FLAGS_PS2_MODE) ? MODE_PS2 : MODE_PS1;
}

static void settings_store_usb_flags(uint8_t usb_flags) {
    uint8_t flags = (settings.sys_flags & ~SETTINGS_SYS_FLAGS_USB_MODE) | usb_flags;
    if (flags != settings.sys_flags) {
        settings.sys_flags = flags;
        SETTINGS_UPDATE_FIELD(sys_flags);
    }
}

bool settings_get_mca_enabled(void) {
    return (settings.sys_flags & SETTINGS_SYS_FLAGS_MCA_ENABLED) != 0;
}

/* Disabling leaves a DevLink selection alone; only PS3 falls back to Normal. */
void settings_set_mca_enabled(bool enabled) {
    if (enabled)
        settings_set_usb_mode(USB_MODE_MCA);
    else if (settings_get_mca_enabled())
        settings_store_usb_flags(0);
}

bool settings_get_tap_switches_card(void) {
    return (settings.sys_flags & SETTINGS_SYS_FLAGS_TAP_SWITCHES_CARD) != 0;
}

void settings_set_tap_switches_card(bool enabled) {
    if (enabled != settings_get_tap_switches_card()) {
        settings.sys_flags ^= SETTINGS_SYS_FLAGS_TAP_SWITCHES_CARD;
        SETTINGS_UPDATE_FIELD(sys_flags);
    }
}

int settings_get_usb_mode(bool current) {
    if (current && temp_usb_mode == USB_MODE_MASS)
        return USB_MODE_MASS;
    if (settings_get_mca_enabled())
        return USB_MODE_MCA;
#if WITH_DEVLINK
    if (settings.sys_flags & SETTINGS_SYS_FLAGS_DEVLINK)
        return USB_MODE_DEVLINK;
#endif
    return USB_MODE_UART;
}

void settings_set_usb_mode(int mode) {
    uint8_t usb_flags;
    switch (mode) {
        case USB_MODE_MASS:
            temp_usb_mode = USB_MODE_MASS;
            return;
        case USB_MODE_UART: usb_flags = 0; break;
        case USB_MODE_MCA: usb_flags = SETTINGS_SYS_FLAGS_MCA_ENABLED; break;
#if WITH_DEVLINK
        case USB_MODE_DEVLINK: usb_flags = SETTINGS_SYS_FLAGS_DEVLINK; break;
#endif
        default: return;
    }

    /* Clear the Mass override even when the saved mode already matches. */
    temp_usb_mode = mode;
    if (!sd_is_initialized())
        mode_selected_without_sd |= SETTINGS_SYS_FLAGS_USB_MODE;
    settings_store_usb_flags(usb_flags);
    settings_store_sync();
}

void settings_set_mode(int mode) {
    if (mode == MODE_TEMP_PS1) {
        if (settings_get_mode(false) == MODE_PS2)
            tempmode = MODE_TEMP_PS1;
        return;
    }
    if (mode != MODE_PS1 && mode != MODE_PS2)
        return;

    tempmode = mode;
    if (!sd_is_initialized())
        mode_selected_without_sd |= SETTINGS_SYS_FLAGS_BOOT_MODE;
    uint8_t flags = settings.sys_flags & ~SETTINGS_SYS_FLAGS_BOOT_MODE;
    if (mode == MODE_PS2)
        flags |= SETTINGS_SYS_FLAGS_PS2_MODE;
    if (flags != settings.sys_flags) {
        settings.sys_flags = flags;
        SETTINGS_UPDATE_FIELD(sys_flags);
    }
    settings_store_sync();
}

bool settings_get_ps1_autoboot(void) {
    return (settings.ps1_flags & SETTINGS_PS1_FLAGS_AUTOBOOT);
}

void settings_set_ps1_autoboot(bool autoboot) {
    if (autoboot != settings_get_ps1_autoboot())
        settings.ps1_flags ^= SETTINGS_PS1_FLAGS_AUTOBOOT;
    SETTINGS_UPDATE_FIELD(ps1_flags);
}

bool settings_get_ps1_game_id(void) {
    return (settings.ps1_flags & SETTINGS_PS1_FLAGS_GAME_ID);
}

void settings_set_ps1_game_id(bool enabled) {
    if (enabled != settings_get_ps1_game_id())
        settings.ps1_flags ^= SETTINGS_PS1_FLAGS_GAME_ID;
    SETTINGS_UPDATE_FIELD(ps1_flags);
}

bool settings_get_ps1_controllercombo(void) {
    return (settings.ps1_flags & SETTINGS_PS1_FLAGS_CTRL_COMBO);
}

void settings_set_ps1_controllercombo(bool controllercombo) {
    if (controllercombo != settings_get_ps1_controllercombo())
        settings.ps1_flags ^= SETTINGS_PS1_FLAGS_CTRL_COMBO;
    SETTINGS_UPDATE_FIELD(ps1_flags);
}

bool settings_get_ps2_autoboot(void) {
    return (settings.ps2_flags & SETTINGS_PS2_FLAGS_AUTOBOOT);
}

void settings_set_ps2_autoboot(bool autoboot) {
    if (autoboot != settings_get_ps2_autoboot())
        settings.ps2_flags ^= SETTINGS_PS2_FLAGS_AUTOBOOT;
    SETTINGS_UPDATE_FIELD(ps2_flags);
}

bool settings_get_ps2_game_id(void) {
    return (settings.ps2_flags & SETTINGS_PS2_FLAGS_GAME_ID);
}

void settings_set_ps2_game_id(bool enabled) {
    if (enabled != settings_get_ps2_game_id())
        settings.ps2_flags ^= SETTINGS_PS2_FLAGS_GAME_ID;
    SETTINGS_UPDATE_FIELD(ps2_flags);
}

uint8_t settings_get_display_timeout() {
    return settings.display_timeout;
}

uint8_t settings_get_display_dim_timeout(void) {
    return display_dim_delays[(settings.sys_flags & SETTINGS_SYS_FLAGS_DIM_MASK) >> SETTINGS_SYS_FLAGS_DIM_SHIFT];
}

uint8_t settings_get_display_contrast() {
    return settings.display_contrast;
}

uint8_t settings_get_display_vcomh() {
    return settings.display_vcomh;
}

bool settings_get_display_flipped() {
    return (settings.sys_flags & SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY);
}

void settings_set_display_timeout(uint8_t display_timeout) {
    settings.display_timeout = display_timeout;
    SETTINGS_UPDATE_FIELD(display_timeout);
}

void settings_set_display_dim_timeout(uint8_t timeout) {
    if (timeout == settings_get_display_dim_timeout())
        return;
    for (unsigned i = 0; i < sizeof(display_dim_delays); ++i) {
        if (display_dim_delays[i] == timeout) {
            settings.sys_flags = (settings.sys_flags & ~SETTINGS_SYS_FLAGS_DIM_MASK) | (i << SETTINGS_SYS_FLAGS_DIM_SHIFT);
            SETTINGS_UPDATE_FIELD(sys_flags);
            return;
        }
    }
}

void settings_set_display_contrast(uint8_t display_contrast) {
    settings.display_contrast = display_contrast;
    SETTINGS_UPDATE_FIELD(display_contrast);
}

void settings_set_display_vcomh(uint8_t display_vcomh) {
    settings.display_vcomh = display_vcomh;
    SETTINGS_UPDATE_FIELD(display_vcomh);
}

void settings_set_display_flipped(bool flipped) {
    if (flipped != settings_get_display_flipped())
        settings.sys_flags ^= SETTINGS_SYS_FLAGS_FLIPPED_DISPLAY;
    SETTINGS_UPDATE_FIELD(sys_flags);
}
