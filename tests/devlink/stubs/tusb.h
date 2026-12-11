#pragma once

#include <stdbool.h>
#include <stdint.h>

bool tud_cdc_n_connected(uint8_t interface);
void tud_cdc_n_read_flush(uint8_t interface);
bool tud_cdc_n_write_clear(uint8_t interface);
uint32_t tud_cdc_n_read(uint8_t interface, void *buffer, uint32_t length);
uint32_t tud_cdc_n_write(uint8_t interface, const void *buffer, uint32_t length);
uint32_t tud_cdc_n_write_flush(uint8_t interface);
void tud_cdc_line_state_cb(uint8_t interface, bool dtr, bool rts);
void tud_umount_cb(void);
