#pragma once

#include <stdbool.h>
#include <stdint.h>

void settings_prepare_session(void);
void settings_init(void);

int settings_get_ps1_card(void);
int settings_get_ps1_channel(void);
int settings_get_ps1_boot_channel(void);
void settings_set_ps1_card(int x);
void settings_set_ps1_channel(int x);
void settings_set_ps1_boot_channel(int x);
bool settings_get_ps1_controllercombo(void);
void settings_set_ps1_controllercombo(bool controllercombo);
uint8_t settings_get_ps1_maxcardidx(void);
void settings_set_ps1_maxcardidx(uint8_t x);
uint8_t settings_get_ps1_maxchannels(void);
void settings_set_ps1_maxchannels(uint8_t x);

int settings_get_ps2_card(void);
int settings_get_ps2_channel(void);
int settings_get_ps2_boot_channel(void);
uint8_t settings_get_ps2_cardsize(void);
int settings_get_ps2_variant(void);
void settings_set_ps2_card(int x);
void settings_set_ps2_channel(int x);
void settings_set_ps2_boot_channel(int x);
void settings_set_ps2_cardsize(uint8_t size);
void settings_set_ps2_variant(int x);
uint8_t settings_get_ps2_maxcardidx(void);
void settings_set_ps2_maxcardidx(uint8_t x);
uint8_t settings_get_ps2_maxchannels(void);
void settings_set_ps2_maxchannels(uint8_t x);

enum {
    MODE_PS1 = 0,
    MODE_PS2 = 1,
    MODE_TEMP_PS1 = 2,
};

enum {
    PS2_VARIANT_RETAIL  = 0, // Retail
    PS2_VARIANT_COH     = 1, // Arcade. Port 1
    PS2_VARIANT_PROTO   = 2, // Prototype
    PS2_VARIANT_SC2 = 3,    // Arcade. port 2
};

enum {
    USB_MODE_UART = 0,
    USB_MODE_MCA = 1,
    USB_MODE_MASS = 2,
    USB_MODE_DEVLINK = 3
};

/* Normal, PS3 and DevLink persist; current also reports the temporary Mass
   override. DevLink runs on the Boot Mode's bus instead of emulating a card. */
int settings_get_usb_mode(bool current);
void settings_set_usb_mode(int mode);
int settings_get_mode(bool current);
void settings_set_mode(int mode);
#if WITH_MX4SIO
bool settings_get_mx4sio(void);
void settings_set_mx4sio(bool enabled);
/* Save at the mode boundary, with Core 1 stopped. */
void settings_save_mx4sio(void);
#endif
bool settings_get_mca_enabled(void);
void settings_set_mca_enabled(bool enabled);
bool settings_get_tap_switches_card(void);
void settings_set_tap_switches_card(bool enabled);
bool settings_get_ps1_autoboot(void);
void settings_set_ps1_autoboot(bool autoboot);
bool settings_get_ps1_game_id(void);
void settings_set_ps1_game_id(bool enabled);
bool settings_get_ps2_autoboot(void);
void settings_set_ps2_autoboot(bool autoboot);
bool settings_get_ps2_game_id(void);
void settings_set_ps2_game_id(bool enabled);

#define IDX_MIN 1
#define IDX_BOOT 0
#define CHAN_MIN 1

uint8_t settings_get_display_timeout(void);
uint8_t settings_get_display_dim_timeout(void);
uint8_t settings_get_display_contrast(void);
uint8_t settings_get_display_vcomh(void);
bool    settings_get_display_flipped(void);
void settings_set_display_timeout(uint8_t display_timeout);
void settings_set_display_dim_timeout(uint8_t timeout);
void settings_set_display_contrast(uint8_t display_contrast);
void settings_set_display_vcomh(uint8_t display_vcomh);
void settings_set_display_flipped(bool flipped);
