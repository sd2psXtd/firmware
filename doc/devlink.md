# DevLink Mode

DevLink is a USB mode for PS1 and retail PS2 homebrew development through a
direct memory-card slot. It owns the console pins and USB session while
selected, in place of card emulation. The PS1/PS2 memory-card dispatchers and their MMCE paths are separate.


## Entering DevLink

Select **USB Mode → DevLink** on the display, or enter on the USB serial
console:

```
set mode devlink [ps1|ps2]
```

DevLink runs on the bus of the **Boot Mode**: PS1 or PS2. Changing the Boot
Mode while DevLink is selected moves it to the other bus; the optional
`ps1`/`ps2` argument sets the Boot Mode first. DevLink replaces **Normal** or
**PS3**, as those replace it. Leave it with **USB Mode → Normal/PS3**, or
`set mode normal` / `set mode mca`. While DevLink runs, the serial console
refuses card, channel and game commands. The settings file stores it as the
USB mode:

```ini
[General]
Mode=PS1
USBMode=DevLink
```

The USB mode is persisted in the existing flash settings, so DevLink
survives a reboot or power cycle until it is left. Firmware built without
DevLink keeps the saved selection but starts Normal. A device
with DevLink already saved can boot it without a mounted SD card. The bridge
borrows the card image buffer, which DevLink does not otherwise use (`bigmem`
on PSRAM builds, `cache` otherwise; `src/devlink/shared.h`), for its queues,
link state and frame buffers (24 KB) and clears it when the mode ends.
PSRAM, when fitted, is initialized for the output backlog. Choosing another
USB mode or Boot Mode stops the bridge, releases its PIO state machines, and
re-enumerates USB.

## USB profile

DevLink Mode keeps the normal serial console and adds a second, binary CDC
port for DevLink data (like FlipperMCE's USB Gecko Mode):

| Interface | Use |
|---|---|
| 0-1 (CDC 0, string "Board CDC") | serial console and log, as in the other modes; 1200 baud enters the bootloader |
| 2 | picotool reset interface (`picotool reboot` works) |
| 3-4 (CDC 1, string "PSX DevLink") | DevLink data |

The device reports product string `PSX DevLink`, a `-DL` serial suffix and
device revision `0x0101` on the firmware's Pico CDC VID/PID, so hosts keep the
two-port profile apart from the normal one. On macOS the data port is the
`usbmodem…4` device (interface 3), the console `usbmodem…1`. MCA and MSC are
not offered while DevLink runs. The host chooses the explicit data port.

The GUI shows a DevLink screen: data port state (Port closed, Port open,
Linked, Stalled), the console bus, bytes to the PC and to the console with activity
indicators, and a status line.

DTR opens a bridge connection. The firmware first sends a link status record,
then the backlog, then live records, and a new link status record whenever the
link state or console session changes. The port stays open across session
changes. After two seconds without a valid exchange the display shows
**Stalled** and the host sees link-down. Valid polling restores link-up.
A host must treat this as a new connection even if the session ID is reused.

Core 0 owns CDC and Core 1 owns console polling. The queues hold 32 records
to USB and 16 to the console. The SIO link keeps a window of four frames
in flight. A full USB queue eventually closes the receive window.

Closing the port or losing the session cancels unsent commands, including
a reply prepared before the console selects the adapter. If a transmitted
command still awaits acknowledgement, the bridge forces a new handshake
to avoid replaying it. A disconnect cannot undo a command the console
already received. Check the console state before retrying an interrupted run.

Only TTY output events are retained while the port is closed. Responses
and other packets are discarded. The backlog holds
32768 slots of 256 bytes in PSRAM (8 MB), or 32 records in RAM without PSRAM;
the oldest is dropped when full. Each slot is written and read with one DMA
and a 2 ms timeout. If a PSRAM transfer stalls, it is aborted and the backlog
continues in the 32 RAM slots; the DevLink screen then shows "PSRAM error". Records still in the USB buffer when the host closes the port
are lost.

The C frame, link and USB codecs in `src/devlink/protocol` are a snapshot of
the corresponding files in the accompanying PSX DevLink project. Update both
copies together when changing the draft wire contract.

## Direct PS1 and retail PS2 ports

Selection `0x8D` is provisional. Frames are 21–256 bytes; on PS1 both sides
know the exchange length (the longer frame) after 15 bytes and the adapter
stops acknowledging after it, PS2 clocks 256 bytes. DevLink uses its own PIO
state machines. On PS1 the ACK uses the fast PS1MMCE timing (clock divider
24), so the console can calibrate SIO0 well above the 250 kHz card rate. The console initiates every
poll. The adapter precomputes its reply, and Core 1 can capture the last RX
byte before rearming on deselect. Timeout, short frames, and bad CRC do not
commit received data.

In PS1 mode, both outputs use open-drain signaling. In PS2 mode, DAT stays
high impedance and ACK can only pull low during the beginning of a standard
`0x81 0x11` card probe. The probe must finish before `0x8D` is eligible.
One probe permits the next custom exchange within 25 ms. The firmware
consumes the permission on the next selection and releases both outputs at
the end of each transfer. Use a single SIO2 ownership interval for the
probe/exchange pair. The dedicated mode handles this probe and DevLink
traffic. Arcade-specific timing and multitap routing remain outside the
initial qualification.

## Verification

Run the native bridge and CDC checks with `tests/devlink/run.sh`. They cover
link replacement, queue pressure, fragmented CDC writes, and session teardown.
The ordinary PS1, MCA and MSC host suites also cover profile and mode transitions.

Before qualifying physical use, capture SEL, CLK, CMD, DAT and ACK on both
direct slots. Verify PS1 open-drain behavior, PS2 pre-probe high impedance,
lease expiry, response alignment, and deselection after the exchange length.
On a PS1, expect an upload of about 60 KiB/s, a ping of 3 ms and lossless
console TTY output at about 48 KiB/s.
Exercise USB reconnect, both transport settings, and transitions back to
standard card emulation and MCA/MSC. Confirm representative retail consoles
and board variants before broadening compatibility claims. A cross-build
only verifies compilation and linking.
