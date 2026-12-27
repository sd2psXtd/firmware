#pragma once

#include <stdbool.h>
#include <stdint.h>

void devlink_cdc_init(void);
void devlink_cdc_task(void);
void devlink_cdc_stop(void);
/* The host holds the port open (DTR). */
bool devlink_cdc_port_open(void);
/* Console output kept for the next host, in packets. */
uint32_t devlink_cdc_backlog(void);
/* False without PSRAM, or once a stalled PSRAM transfer moved it to RAM. */
bool devlink_cdc_backlog_in_psram(void);
