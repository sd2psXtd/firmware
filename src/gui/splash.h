#pragma once

#include <stdint.h>
#include <config.h>
#include <stdbool.h>

extern uint8_t splash_img[(DISPLAY_HEIGHT * DISPLAY_WIDTH / 8) + 8];
extern bool splash_game_image_available;
/* A splash image was installed from splash.bin; set by splash_init(). */
extern bool custom_boot_splash_available;

extern void splash_init(void);
extern void splash_load_usb(void);
/* Remove an installed splash image so the built-in one is used from the next boot.
 * Returns false if no custom splash was installed. */
extern bool splash_reset_default(void);
extern void splash_update_current(const char* card_folder, const char* card_base, int chan_idx);
