# MX4SIO mode tests

MX4SIO mode (`src/mx4sio`) is a port of FlipperMCE SDGecko Mode. The SD
protocol, prefetch ring, write hand-off and lifecycle are FlipperMCE's code.
The bus side follows the PS2SDK
[mx4sio_bd](https://github.com/ps2dev/ps2sdk/tree/master/iop/sio/mx4sio_bd)
driver and the MX4SIO adapter schematic: SPI mode 3, /ATT wired to the SD
card's CS with gaps permitted between bytes, /ACK held low while a card
is present, and polling for R1, data tokens, write responses and busy.

```sh
python3 tests/mx4sio/test_select.py    # PIO programs, cycle by cycle
python3 tests/mx4sio/test_protocol.py  # mx4sio.c + mx4sio_card.c vs. a mx4sio_bd host
```

`test_select.py` runs the three PIO programs from `mx4sio_spi.pio` at five
PIO cycles per half clock (240 MHz PIO, 24 MHz SIO2). It checks byte-by-byte
SEL gaps, including SEL rising with the last clock edge, and gaps between
the 256-byte transfers of a sector. It also checks that startup waits out
an active transfer and deselected clocks leave queued responses intact.

`test_protocol.c` compiles the firmware's Core 0 and Core 1 sources against
a byte-level model of the PIO FIFOs, the writer's look-ahead and fill, and
DMA (`stubs/sim.h`). A host written after `mx4sio_bd`
(`spi_sdcard_driver.c` and `mx4sio.c`) uses the same dummy bytes, transfer splits,
poll limits and raw SIO2 byte check after the read CRC. It initialises the
card, reads CSD and CID, and runs multi-block
reads and writes against a RAM disk, with a fast and a slow SD backend and
clocks while deselected in between. It checks that ACK is driven low while
the mode runs and released after it stops. It also covers write and read errors, CRC
checking after CMD59, address errors, recovery by re-initialisation, the
CMD62 exit command, and stopping the mode with a block still being written.

Neither test models pin delays, real DMA timing or electrical behaviour;
those need a PS2 and a logic analyser.
