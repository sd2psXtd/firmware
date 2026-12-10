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

static uint8_t saved_settings[24];
static bool mca_profile;
static unsigned default_card_switches;
static unsigned settings_writes;
static bool sd_mounted = true, sd_inserted = true;
static unsigned sd_mount_attempts, sd_fatal_count, ini_reads, ini_writes;
static const char *ini_mode = "DevLink";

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
    assert(required && !sd_mounted);
    ++sd_mount_attempts;
    sd_mounted = sd_inserted;
    if (!sd_mounted)
        fatal(0, "missing SD");
}
int sd_exists(const char *path) { (void)path; assert(sd_mounted); return 1; }
int sd_mkdir(const char *path) { (void)path; return 0; }
int sd_open(const char *path, int flags) { (void)path; (void)flags; return 1; }
int sd_close(int fd) { (void)fd; return 0; }
int sd_write(int fd, void *value, size_t length) {
    (void)fd;
    (void)value;
    assert(sd_mounted);
    ++ini_writes;
    return (int)length;
}
int ini_parse_sd_file(int fd, ini_handler handler, void *user) {
    (void)fd;
    assert(sd_mounted);
    ++ini_reads;
    handler(user, "General", "Mode", ini_mode);
    handler(user, "PS2", "MaxChannels", "12");
    return 0;
}

/* settings_init reads the same persisted structure used by settings.c. */
wear_leveling_status_t wear_leveling_init(void) { return WEAR_LEVELING_SUCCESS; }
wear_leveling_status_t wear_leveling_read(uint32_t address, void *value, size_t length) {
    assert(address == 0 && length == sizeof(saved_settings));
    memcpy(value, saved_settings, length);
    return WEAR_LEVELING_SUCCESS;
}

bool mca_device_profile_is_mca(void) { return mca_profile; }
bool mca_protocol_idle(void) { return true; }
void mca_protocol_set_ready(bool ready) { (void)ready; }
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

static void check_late_mount(int mode) {
    load_persistent_mode(MODE_DEVLINK);
    sd_mount_attempts = sd_fatal_count = ini_reads = ini_writes = 0;
    sd_mounted = sd_inserted = false;
    settings_prepare_session();
    assert(sd_mount_attempts == 0 && ini_reads == 0);

    if (mode == USB_MODE_MASS)
        settings_set_usb_mode(USB_MODE_MASS);
    else
        settings_set_mode(mode);
    settings_prepare_session();
    assert(sd_mount_attempts == 1 && sd_fatal_count == 1 && ini_reads == 0);

    sd_inserted = true;
    settings_prepare_session();
    assert(sd_mount_attempts == 2 && sd_mounted);
    if (mode == USB_MODE_MASS) {
        assert(settings_get_usb_mode(true) == USB_MODE_MASS && ini_reads == 0);
        settings_set_usb_mode(settings_get_usb_mode(false));
        settings_prepare_session();
        assert(settings_get_mode(true) == MODE_DEVLINK);
    } else {
        settings_prepare_session();
        assert(settings_get_mode(true) == mode && ini_reads == 2);
    }
    assert(settings_get_ps2_maxchannels() == 12);
    assert(sd_mount_attempts == 2 && ini_writes == 0);

    /* A regular cold boot still honors the INI's mode. */
    settings_init();
    settings_prepare_session();
    assert(settings_get_mode(true) == MODE_DEVLINK && sd_mount_attempts == 2);
}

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

    settings_set_usb_mode(USB_MODE_MCA);
    settings_set_mode(MODE_DEVLINK);
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK);
    assert(settings_get_usb_mode(false) == USB_MODE_MCA);
    assert(!settings_get_devlink_ps2());
    settings_set_devlink_mode(true);
    settings_init();
    assert(settings_get_mode(true) == MODE_DEVLINK && settings_get_devlink_ps2());
    settings_set_mode(MODE_TEMP_PS1);
    assert(settings_get_mode(true) == MODE_DEVLINK);
    settings_set_usb_mode(USB_MODE_MASS);
    assert(settings_get_usb_mode(true) == USB_MODE_MASS);
    settings_set_usb_mode(settings_get_usb_mode(false));
    assert(settings_get_usb_mode(true) == USB_MODE_DEVLINK);
    settings_set_mode(MODE_PS2);
    assert(settings_get_mode(false) == MODE_PS2 && settings_get_usb_mode(true) == USB_MODE_MCA);

    check_late_mount(MODE_PS1);
    check_late_mount(MODE_PS2);
    check_late_mount(USB_MODE_MASS);

    puts("mode reset regression passed");
    return 0;
}
