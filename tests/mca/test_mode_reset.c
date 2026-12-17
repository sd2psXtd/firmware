#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ps1/ps1_cardman.h"
#include "ps1/mmce/ps1_mmce.h"
#include "ps1/card_emu/ps1_card_backend.h"
#include "settings.h"
#include "wear_leveling/wear_leveling.h"
#include "sd.h"
#include "ini.h"

static uint8_t saved_settings[512];
static bool mca_profile;
static unsigned default_card_switches;
static unsigned settings_writes;
static bool sd_mounted = true, sd_inserted = true;
static unsigned sd_mount_attempts, sd_fatal_count, ini_reads, ini_writes;
typedef struct {
    char ini[4096];
    size_t ini_length;
    uint8_t journal[32];
    size_t journal_length;
} test_card_t;
static test_card_t cards[2], *card = &cards[0];
#define written_ini (card->ini)
#define written_ini_length (card->ini_length)
enum { INI_READ_FD, INI_WRITE_FD, JOURNAL_READ_FD, JOURNAL_WRITE_FD };
static const char *ini_mode, *ini_usb, *ini_mca;
/* Parse what the firmware last wrote instead of the fixed keys above. */
static bool ini_follows_writes;
static bool fail_open, fail_close, fail_journal_write, fail_journal_close, fail_journal_read;
static int fail_write_after = -1;

/* An edit made to settings.ini on a computer: replace the last occurrence. */
static void ini_edit(const char *old, const char *new) {
    char *at = NULL;
    for (char *next = strstr(written_ini, old); next; next = strstr(next + 1, old))
        at = next;
    assert(at && strlen(written_ini) - strlen(old) + strlen(new) < sizeof(written_ini));
    char tail[sizeof(written_ini)];
    strcpy(tail, at + strlen(old));
    strcpy(at, new);
    strcat(at, tail);
    written_ini_length = strlen(written_ini);
}

void fatal(int error, const char *format, ...) {
    (void)error;
    (void)format;
    ++sd_fatal_count;
}
int multicore_lockout_victim_is_initialized(unsigned int core) { (void)core; return 0; }
void multicore_lockout_start_blocking(void) {}
void multicore_lockout_end_blocking(void) {}
wear_leveling_status_t wear_leveling_write(uint32_t address, const void *value, size_t length) {
    assert(address + length <= sizeof(saved_settings));
    memcpy(saved_settings + address, value, length);
    settings_writes++;
    return WEAR_LEVELING_SUCCESS;
}
bool sd_is_initialized(void) { return sd_mounted; }
void sd_init(bool required) {
    assert(!sd_mounted);
    ++sd_mount_attempts;
    sd_mounted = sd_inserted;
    if (!sd_mounted && required)
        fatal(0, "missing SD");
}
static bool is_journal(const char *path) {
    return strcmp(path, "/.sd2psx/settings.txn") == 0;
}

int sd_exists(const char *path) {
    assert(sd_mounted);
    return !is_journal(path) || card->journal_length != 0;
}
int sd_mkdir(const char *path) { (void)path; return 0; }
int sd_open(const char *path, int flags) {
    if (is_journal(path)) {
        if (flags & O_TRUNC) {
            card->journal_length = 0;
            return JOURNAL_WRITE_FD;
        }
        return card->journal_length ? JOURNAL_READ_FD : -1;
    }
    if ((flags & O_TRUNC) && fail_open)
        return -1;
    if (flags & O_TRUNC) {
        written_ini_length = 0;
        written_ini[0] = '\0';
        return INI_WRITE_FD;
    }
    return INI_READ_FD;
}
int sd_close(int fd) {
    return (fd == INI_WRITE_FD && fail_close) || (fd == JOURNAL_WRITE_FD && fail_journal_close) ? -1 : 0;
}
int sd_remove(const char *path) {
    assert(is_journal(path));
    card->journal_length = 0;
    return 0;
}
int sd_filesize(int fd) {
    assert(fd == JOURNAL_READ_FD);
    return (int)card->journal_length;
}
int sd_read(int fd, void *value, size_t length) {
    assert(fd == JOURNAL_READ_FD);
    assert(length == card->journal_length);
    if (fail_journal_read)
        --length;
    memcpy(value, card->journal, length);
    return (int)length;
}
int sd_write(int fd, void *value, size_t length) {
    assert(fd == INI_WRITE_FD);
    assert(sd_mounted);
    if (fail_write_after == 0) {
        size_t partial = length / 2;
        memcpy(written_ini + written_ini_length, value, partial);
        written_ini_length += partial;
        written_ini[written_ini_length] = '\0';
        return (int)partial;
    }
    if (fail_write_after > 0)
        --fail_write_after;
    assert(written_ini_length + length < sizeof(written_ini));
    memcpy(written_ini + written_ini_length, value, length);
    written_ini_length += length;
    written_ini[written_ini_length] = '\0';
    ++ini_writes;
    return (int)length;
}
int sd_write_once(int fd, const void *value, uint32_t length, uint32_t *written) {
    if (fd == JOURNAL_WRITE_FD) {
        assert(length <= sizeof(card->journal));
        *written = fail_journal_write ? length / 2 : length;
        memcpy(card->journal, value, *written);
        card->journal_length = *written;
        return *written == length ? 0 : -1;
    }
    *written = sd_write(fd, (void *)value, length);
    return *written == length ? 0 : -1;
}
int ini_parse_sd_file(int fd, ini_handler handler, void *user) {
    assert(fd == INI_READ_FD);
    assert(sd_mounted);
    ++ini_reads;
    if (ini_follows_writes) {
        char copy[sizeof(written_ini)], section[16] = "";
        strcpy(copy, written_ini);
        for (char *line = strtok(copy, "\n"); line; line = strtok(NULL, "\n")) {
            char *equals = strchr(line, '=');
            if (line[0] == '[') {
                snprintf(section, sizeof(section), "%.*s", (int)strlen(line) - 2, line + 1);
            } else if (equals) {
                *equals = '\0';
                handler(user, section, line, equals + 1);
            }
        }
        return 0;
    }
    if (ini_mode)
        handler(user, "General", "Mode", ini_mode);
    if (ini_usb)
        handler(user, "General", "USBMode", ini_usb);
    if (ini_mca)
        handler(user, "General", "MCA", ini_mca);
    handler(user, "PS2", "MaxChannels", "12");
    return 0;
}

/* settings_init reads the same persisted structure used by settings.c. */
wear_leveling_status_t wear_leveling_init(void) { return WEAR_LEVELING_SUCCESS; }
wear_leveling_status_t wear_leveling_read(uint32_t address, void *value, size_t length) {
    assert(address + length <= sizeof(saved_settings));
    memcpy(value, saved_settings + address, length);
    return WEAR_LEVELING_SUCCESS;
}

bool mca_device_profile_is_mca(void) { return mca_profile; }
bool mca_protocol_idle(void) { return true; }
void mca_protocol_switch_delay(uint32_t milliseconds) { (void)milliseconds; }

uint64_t time_us_64(void) { return 100; }
void sleep_ms(uint32_t milliseconds) { (void)milliseconds; }
int input_is_any_down(void) { return 0; }
bool ps1_cardman_needs_update(void) { return false; }
void ps1_cardman_switch_default(void) { default_card_switches++; }
int game_db_get_current_parent(char *id) { (void)id; return 0; }
int game_db_update_game(const char *id) { (void)id; return 0; }
void ps1_cardman_next_idx(void) {}
void ps1_cardman_prev_idx(void) {}
void ps1_cardman_next_channel(void) {}
void ps1_cardman_prev_channel(void) {}
void ps1_cardman_switch_bootcard(void) {}
void ps1_cardman_set_idx(int index) { (void)index; }
void ps1_cardman_set_channel(int channel) { (void)channel; }
void ps1_cardman_set_game_id(const char *id) { (void)id; }
void ps1_cardman_close(void) {}
void ps1_cardman_open(void) {}
void ps1_memory_card_exit(void) {}
void ps1_memory_card_enter(void) {}
void ps1_mc_data_interface_flush(void) {}
bool ps1_mmce_fs_can_switch_card(void) { return true; }
void ps1_mmce_fs_reset(void) {}
void ps1_mmce_fs_card_switch(void) {}
static bool backend_idle(void) { return true; }
ps1_memory_card_backend_t *ps1_card_backend_get(void) {
    static ps1_memory_card_backend_t backend = {
        .idle = backend_idle, .switch_delay = mca_protocol_switch_delay,
    };
    return &backend;
}

static void load_persistent_mode(int mode) {
    memset(saved_settings, 0, sizeof(saved_settings));
    /* Let production code initialize/serialize its own versioned layout. */
    settings_init();
    settings_set_mode(mode);
    settings_init();
}

static void reset_with_profile(bool mca) {
    mca_profile = mca;
    ps1_mmce_reset(false);
    ps1_mmce_task();
}

enum {
    SYS_FLAGS_OFFSET = 14,
    MCA_BIT = 1u << 2,
    DEVLINK_BIT = 1u << 6,
    USB_BITS = MCA_BIT | DEVLINK_BIT,
};

static void load_persistent_usb_mode(int mode, int usb_mode) {
    load_persistent_mode(mode);
    settings_set_usb_mode(usb_mode);
    settings_init();
}

#if WITH_DEVLINK
/* DevLink, PS3 and Normal are one saved USB mode: picking one replaces the
   other, and the boot mode (DevLink's bus) is independent of it. */
static void check_usb_mode_exclusive(void) {
    for (int mode = MODE_PS1; mode <= MODE_PS2; ++mode) {
        load_persistent_usb_mode(mode, USB_MODE_DEVLINK);
        assert(settings_get_mode(true) == mode && !settings_get_mca_enabled());
        assert(settings_get_usb_mode(false) == USB_MODE_DEVLINK && settings_get_usb_mode(true) == USB_MODE_DEVLINK);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == DEVLINK_BIT);
        assert(strstr(written_ini, mode == MODE_PS2 ? "Mode=PS2\nUSBMode=DevLink\n" : "Mode=PS1\nUSBMode=DevLink\n"));

        /* Disabling PS3 (the MCA debug exit) leaves DevLink alone. */
        unsigned writes = settings_writes;
        settings_set_mca_enabled(false);
        assert(settings_writes == writes && settings_get_usb_mode(true) == USB_MODE_DEVLINK);

        /* Changing the boot mode moves DevLink to the other bus. */
        settings_set_mode(!mode);
        assert(settings_get_mode(false) == !mode && settings_get_usb_mode(true) == USB_MODE_DEVLINK);
        settings_set_mode(mode);

        settings_set_usb_mode(USB_MODE_MCA);
        settings_init();
        assert(settings_get_usb_mode(true) == USB_MODE_MCA && settings_get_mode(true) == mode);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == MCA_BIT);
        assert(strstr(written_ini, "USBMode=PS3\n"));

        settings_set_usb_mode(USB_MODE_DEVLINK);
        assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK && !settings_get_mca_enabled());
        settings_set_usb_mode(USB_MODE_UART);
        settings_init();
        assert(settings_get_usb_mode(true) == USB_MODE_UART);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == 0);
        assert(strstr(written_ini, "USBMode=Normal\n"));
    }

    /* Mass is a temporary override on top of DevLink. */
    load_persistent_usb_mode(MODE_PS1, USB_MODE_DEVLINK);
    unsigned writes = settings_writes;
    settings_set_usb_mode(USB_MODE_MASS);
    assert(settings_get_usb_mode(true) == USB_MODE_MASS && settings_get_usb_mode(false) == USB_MODE_DEVLINK);
    settings_set_usb_mode(settings_get_usb_mode(false));
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK && settings_writes == writes);
}

static void check_ini_import(void) {
    static const struct {
        int initial;
        const char *usb, *mca;
        int expected;
    } cases[] = {
        {USB_MODE_UART, "DevLink", NULL, USB_MODE_DEVLINK},
        {USB_MODE_DEVLINK, "PS3", NULL, USB_MODE_MCA},
        {USB_MODE_MCA, "DevLink", NULL, USB_MODE_DEVLINK},
        {USB_MODE_DEVLINK, "Normal", NULL, USB_MODE_UART},
        {USB_MODE_DEVLINK, "bogus", NULL, USB_MODE_DEVLINK},
        /* Files written before USBMode only carry MCA. */
        {USB_MODE_DEVLINK, NULL, "ON", USB_MODE_MCA},
        {USB_MODE_DEVLINK, NULL, "OFF", USB_MODE_DEVLINK},
        {USB_MODE_MCA, NULL, "OFF", USB_MODE_UART},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        load_persistent_usb_mode(MODE_PS2, cases[i].initial);
        ini_usb = cases[i].usb;
        ini_mca = cases[i].mca;
        settings_prepare_session();
        assert(settings_get_usb_mode(true) == cases[i].expected && settings_get_mode(true) == MODE_PS2);
        settings_init();
        assert(settings_get_usb_mode(true) == cases[i].expected);
    }
    ini_usb = ini_mca = NULL;
}

/* DevLink does not need the SD card. Settings changed without it, including
   leaving DevLink, override settings.ini once a card mounts and are written
   to it; everything else is still imported from the file. */
static void check_late_mount(int usb_mode) {
    load_persistent_usb_mode(MODE_PS1, USB_MODE_DEVLINK);
    ini_follows_writes = true;
    ini_edit("MaxChannels=8\n", "MaxChannels=12\n");  /* the [PS2] key */
    sd_mount_attempts = sd_fatal_count = ini_reads = ini_writes = 0;
    sd_mounted = sd_inserted = false;
    settings_init();
    settings_prepare_session();
    assert(sd_mount_attempts == 1 && sd_fatal_count == 0 && ini_reads == 0);

    /* Selecting DevLink's bus keeps it running without the card. */
    settings_set_mode(MODE_PS2);
    settings_set_ps2_cardsize(16);
    settings_prepare_session();
    assert(sd_mount_attempts == 2 && sd_fatal_count == 0);
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK);

    /* A power cycle before the card mounts keeps what changed without it. */
    settings_init();
    settings_prepare_session();
    assert(sd_mount_attempts == 3 && sd_fatal_count == 0);
    sd_mount_attempts = 2;

    settings_set_usb_mode(usb_mode);
    settings_prepare_session();
    assert(sd_mount_attempts == 3 && sd_fatal_count == 1 && ini_reads == 0);

    sd_inserted = true;
    settings_prepare_session();
    assert(sd_mount_attempts == 4 && sd_mounted);
    int saved_usb_mode = usb_mode == USB_MODE_MASS ? USB_MODE_DEVLINK : usb_mode;
    if (usb_mode == USB_MODE_MASS) {
        /* Mass leaves the card to the host; the next session imports it. */
        assert(settings_get_usb_mode(true) == USB_MODE_MASS && ini_reads == 0);
        settings_set_usb_mode(settings_get_usb_mode(false));
        settings_prepare_session();
    }
    assert(ini_reads == 1 && settings_get_usb_mode(true) == saved_usb_mode);
    /* Other keys still come from the file. */
    assert(settings_get_mode(true) == MODE_PS2 && settings_get_ps2_maxchannels() == 12);
    assert(settings_get_ps2_cardsize() == 16);
    assert(strstr(written_ini, "Mode=PS2\n") && strstr(written_ini, "CardSize=16\n"));
    assert(strstr(written_ini, saved_usb_mode == USB_MODE_MCA ? "USBMode=PS3\n" :
                               saved_usb_mode == USB_MODE_UART ? "USBMode=Normal\n" : "USBMode=DevLink\n"));

    /* Once written, a cold boot reads the same choices back. */
    settings_init();
    settings_prepare_session();
    assert(settings_get_usb_mode(true) == saved_usb_mode && settings_get_mode(true) == MODE_PS2);
    assert(settings_get_ps2_cardsize() == 16 && settings_get_ps2_maxchannels() == 12);
    ini_follows_writes = false;
}

static void check_failed_sync_retries(void) {
    for (int failure = 0; failure < 3; ++failure) {
        load_persistent_usb_mode(MODE_PS1, USB_MODE_DEVLINK);
        ini_follows_writes = true;
        sd_mounted = sd_inserted = false;
        settings_set_mode(MODE_PS2);
        settings_set_ps2_cardsize(16);
        settings_init();
        sd_inserted = true;
        fail_open = failure == 0;
        fail_write_after = failure == 1 ? 2 : -1;
        fail_close = failure == 2;
        settings_prepare_session();
        assert(settings_get_mode(false) == MODE_PS2);
        assert(settings_get_ps2_cardsize() == 16);
        assert(card->journal_length != 0);
        /* A fresh boot must publish the journal before importing the INI. */
        settings_init();
        unsigned reads = ini_reads;
        fail_open = fail_close = false;
        fail_write_after = -1;
        settings_prepare_session();
        assert(ini_reads == reads + 1);
        assert(card->journal_length == 0);
        assert(strstr(written_ini, "Mode=PS2\n"));
        assert(strstr(written_ini, "CardSize=16\n"));
        settings_init();
        settings_prepare_session();
        assert(settings_get_mode(false) == MODE_PS2);
        assert(settings_get_ps2_cardsize() == 16);
        ini_follows_writes = false;
    }
}

static void check_interrupted_journal(void) {
    for (int failure = 0; failure < 3; ++failure) {
        load_persistent_usb_mode(MODE_PS1, USB_MODE_DEVLINK);
        ini_follows_writes = true;
        unsigned writes = ini_writes;
        fail_journal_write = failure == 0;
        fail_journal_close = failure == 1;
        settings_set_ps2_cardsize(16);
        if (failure < 2) {
            assert(ini_writes == writes);
            assert(strstr(written_ini, "CardSize=8\n"));
        } else {
            /* A full-length torn journal without a valid checksum is ignored. */
            fail_journal_close = true;
            settings_set_ps2_cardsize(32);
            card->journal[0] ^= 0xff;
            assert(strstr(written_ini, "CardSize=16\n"));
        }
        fail_journal_write = fail_journal_close = false;
        settings_init();
        settings_prepare_session();
        assert(card->journal_length == 0);
        assert(strstr(written_ini, failure == 2 ? "CardSize=32\n" : "CardSize=16\n"));
        ini_follows_writes = false;
    }
}

static void check_recovery_stays_on_its_card(void) {
    load_persistent_usb_mode(MODE_PS1, USB_MODE_DEVLINK);
    ini_follows_writes = true;
    fail_write_after = 2;
    settings_set_ps2_cardsize(16);
    fail_write_after = -1;
    assert(card->journal_length != 0);
    assert(!strstr(written_ini, "CardSize="));

    /* A read failure during recovery keeps the journal and leaves the INI alone. */
    fail_journal_read = true;
    unsigned reads = ini_reads, writes = ini_writes;
    settings_init();
    settings_prepare_session();
    assert(ini_reads == reads && ini_writes == writes);
    assert(card->journal_length != 0);
    fail_journal_read = false;

    card = &cards[1];
    const char other_ini[] = "[General]\nMode=PS2\nUSBMode=PS3\n[PS2]\nCardSize=32\nMaxChannels=32\n";
    strcpy(written_ini, other_ini);
    written_ini_length = strlen(written_ini);
    settings_init();
    settings_prepare_session();
    assert(ini_reads == reads + 1);
    assert(settings_get_usb_mode(true) == USB_MODE_MCA);
    assert(settings_get_mode(false) == MODE_PS2 && settings_get_ps2_maxchannels() == 32);
    assert(settings_get_ps2_cardsize() == 32);
    assert(strcmp(written_ini, other_ini) == 0);
    assert(card->journal_length == 0);

    card = &cards[0];
    settings_init();
    settings_prepare_session();
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK);
    assert(settings_get_mode(false) == MODE_PS1 && settings_get_ps2_cardsize() == 16);
    assert(settings_get_ps2_maxchannels() == 8);
    assert(strstr(written_ini, "CardSize=16\n"));
    assert(card->journal_length == 0);
    ini_follows_writes = false;
}

/* Without changes made in between, a mounted card's settings.ini wins. */
static void check_ini_wins_when_synced(void) {
    load_persistent_usb_mode(MODE_PS1, USB_MODE_UART);
    ini_usb = "DevLink";
    ini_mode = "PS2";
    settings_init();
    settings_prepare_session();
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK && settings_get_mode(true) == MODE_PS2);
    ini_usb = ini_mode = NULL;
}

#else
static void check_disabled_devlink(void) {
    for (int mode = MODE_PS1; mode <= MODE_PS2; ++mode) {
        load_persistent_mode(mode);
        ini_usb = "DevLink";
        settings_prepare_session();
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == DEVLINK_BIT);
        assert(settings_get_mode(true) == mode && settings_get_usb_mode(true) == USB_MODE_UART);
        assert(settings_get_ps2_maxchannels() == 12);

        /* The selection cannot be made here, but survives for a DevLink build. */
        unsigned writes = settings_writes;
        settings_set_usb_mode(USB_MODE_DEVLINK);
        settings_set_mca_enabled(false);
        assert(settings_writes == writes);
        settings_set_mode(!mode);
        assert(strstr(written_ini, "USBMode=DevLink\n") != NULL);
        settings_set_mode(mode);
        settings_init();
        assert(settings_get_usb_mode(true) == USB_MODE_UART);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == DEVLINK_BIT);

        /* Explicitly choosing a USB mode replaces it. */
        ini_usb = NULL;
        settings_set_usb_mode(USB_MODE_UART);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == 0);
        settings_set_usb_mode(USB_MODE_MCA);
        assert((saved_settings[SYS_FLAGS_OFFSET] & USB_BITS) == MCA_BIT);
    }
}
#endif

int main(void) {
    load_persistent_mode(MODE_PS2);
    settings_set_mode(MODE_TEMP_PS1);
    assert(settings_get_mode(true) == MODE_PS1);
    reset_with_profile(true);
    assert(settings_get_mode(false) == MODE_PS2);
    assert(settings_get_mode(true) == MODE_PS2);

    load_persistent_mode(MODE_PS2);
    settings_set_mode(MODE_TEMP_PS1);
    reset_with_profile(false);
    assert(settings_get_mode(false) == MODE_PS2);
    assert(settings_get_mode(true) == MODE_PS2);

    load_persistent_mode(MODE_PS1);
    unsigned before = default_card_switches;
    reset_with_profile(true);
    assert(default_card_switches == before + 1);
    assert(settings_get_mode(false) == MODE_PS1);
    assert(settings_get_mode(true) == MODE_PS1);

    for (int mode = USB_MODE_UART; mode <= USB_MODE_MCA; ++mode) {
        settings_set_usb_mode(mode);
        settings_set_mode(MODE_TEMP_PS1);
        unsigned writes = settings_writes;
        settings_set_usb_mode(USB_MODE_MASS);
        assert(settings_get_usb_mode(true) == USB_MODE_MASS);
        assert(settings_get_usb_mode(false) == mode);
        assert(settings_writes == writes);
        assert(settings_get_mode(true) == MODE_PS1);
        settings_set_usb_mode(-1);
        assert(settings_get_usb_mode(true) == USB_MODE_MASS);
        settings_set_usb_mode(settings_get_usb_mode(false));
        assert(settings_get_usb_mode(true) == mode);
        assert(settings_writes == writes);
        settings_set_usb_mode(USB_MODE_MASS);
        settings_init();
        assert(settings_get_usb_mode(true) == mode);
    }

#if WITH_DEVLINK
    check_usb_mode_exclusive();
    check_ini_import();
    check_late_mount(USB_MODE_UART);
    check_late_mount(USB_MODE_MCA);
    check_late_mount(USB_MODE_MASS);
    check_ini_wins_when_synced();
    check_failed_sync_retries();
    check_interrupted_journal();
    check_recovery_stays_on_its_card();
#else
    check_disabled_devlink();
#endif

    puts("mode reset regression passed");
    return 0;
}
