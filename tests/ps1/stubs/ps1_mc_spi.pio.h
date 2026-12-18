#include "mock_pio.h"

#define PS1_ACK_DELAY_STOCK 29u
#define PS1_ACK_DELAY_FAST 2u

static void cmd_reader_program_init(int pio, uint sm, uint offset) { (void)pio; (void)sm; (void)offset; }
static void dat_writer_program_init(int pio, uint sm, uint offset) { (void)pio; (void)sm; (void)offset; }
