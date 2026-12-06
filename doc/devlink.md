# DevLink Mode

DevLink is a dedicated mode for PS1 and retail PS2 homebrew development through
a direct memory-card slot. It owns the console pins and USB session while
selected. The PS1/PS2 memory-card dispatchers and their MMCE paths are separate.

DevLink is meant for developers and has no menu entry. Enter it on the USB
serial console:

```
set mode devlink [ps1|ps2]
```

Without a bus it keeps the current DevLink bus, or follows the card mode when
coming from PS1 or PS2 card emulation. Leave it with `set mode ps1` or
`set mode ps2`, or with **Boot Mode → PS1/PS2** on the display. While DevLink
runs, the serial console answers `help`, `version`, `ls`, `stat`, `reset` and
`set mode`; card and channel commands are refused. The settings file also
accepts the mode:

```ini
[General]
Mode=DevLink
DevLinkBus=PS1
```

The mode and bus are persisted in the existing flash settings, so DevLink
survives a reboot or power cycle until it is left. A device
with DevLink already saved can boot it without a mounted SD card. The bridge
uses RP2040 RAM and leaves PSRAM initialization to the normal modes. Choosing a new
mode or DevLink bus stops the bridge, releases its PIO state machines, and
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
Linked), the console bus, bytes to the PC and to the console with activity
indicators, and a status line.

DTR opens a bridge connection. The firmware sends a link status record and
accepts application records once the console has negotiated a valid session.
USB disconnect clears the session and invalidates queued traffic. If the
console session changes while USB is open, the firmware sends link-down and
retires the connection until the host reopens it. Core 0 owns CDC and Core 1
owns console polling. The queues hold four records in each direction and the
SIO link has one receive slot. Backpressure leaves a pending receive in its
slot until the USB queue has capacity.

The C frame, link and USB codecs in `src/devlink/protocol` are a snapshot of
the corresponding files in the accompanying PSX DevLink project. Update both
copies together when changing the draft wire contract.

## Direct PS1 and retail PS2 ports

Selection `0x8D` and the 128-byte exchange are provisional. DevLink uses its
own PIO state machines and reuses the clock and ACK sequences of this
firmware's standard PS1 and PS2 PIO programs. The console initiates every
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
lease expiry, response alignment, and deselection at byte 128. `set mode devlink` / `set mode devlink ps2` / `set mode ps1`, the two-port
enumeration, the data port's link status record, `picotool reboot` in DevLink
Mode and persistence across a reset were checked on hardware (2026-12-06).
Exercise USB reconnect, both transport settings, and transitions back to
standard card emulation and MCA/MSC. Confirm representative retail consoles
and board variants before broadening compatibility claims. A cross-build
only verifies compilation and linking.
