/* Boards without PSRAM need 128 KiB for the PS1 card. In PS2 mode
 * the first 24 KiB hold the page cache / template chunk. The rest can
 * hold PS2-only code and scratch buffers. Restore before starting core 1.
 * Keep startup, USB, IRQ infrastructure and mode selection resident. */
.card_pages (NOLOAD) : {
    . = ALIGN(8);
    cache = .;
    . += 24K;
} > RAM
.card_code : {
    __card_code_start = .;
    *ps2_mmceman_commands.c.*(.time_critical*)
    *ps2_mc_commands.c.*(.time_critical*)
    *ps2_mc_auth.c.*(.time_critical*)
    *ps2_card_backend_pio.c.*(.time_critical*)
    *ps2_memory_card.c.*(.time_critical*)
    *ps2_mc_data_interface.c.*(.time_critical*)
    *mx4sio_card.c.*(.time_critical*)
    . = ALIGN(8);
    __card_code_end = .;
} > RAM AT> FLASH
__card_code_source = LOADADDR(.card_code);
.card_scratch (NOLOAD) : {
    __card_scratch_start = .;
    *mcio.c.*(.bss*)
    *ps2_mmceman_fs.c.*(.bss.op_data)
    . = ALIGN(8);
    __card_scratch_end = .;
    . = ABSOLUTE(cache + 128K);
} > RAM
ASSERT(__card_code_end > __card_code_start, "missing card code")
ASSERT(__card_scratch_end <= cache + 128K, "PS2 workspace exceeds PS1 card cache")
