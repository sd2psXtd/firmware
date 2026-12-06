# DevLink boot mode

DevLink is a dedicated mode for PS1 and retail PS2 homebrew development through
a direct memory-card slot. It owns the console pins and USB session while
selected. The PS1/PS2 memory-card dispatchers and their MMCE paths are separate.

On the SD2PSX display, choose **Boot Mode → DevLink** and set **DevLink Bus**
to **PS1** or **PS2**. The settings file also accepts this configuration.

```ini
[General]
Mode=DevLink
DevLinkBus=PS1
```

The boot mode and bus are persisted in the existing flash settings. A device
with DevLink already saved can boot it without a mounted SD card. The bridge
uses RP2040 RAM and leaves PSRAM initialization to the normal modes. A headless
build needs an SD settings file to select or change the mode. Choosing a new
mode or DevLink bus stops the bridge, releases its PIO state machines, and
re-enumerates USB.

## Dedicated USB profile

The device exposes one binary CDC port with product string `PSX DevLink`, a
`-DL` serial suffix, and device revision `0x0101`. The prototype uses the
firmware's Pico CDC VID/PID. Firmware stdio, USB reset commands, MCA, and MSC
are absent from this profile. The host chooses the explicit serial port.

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
lease expiry, response alignment, and deselection at byte 128. Exercise USB
enumeration and reconnect, both transport settings, and transitions back to
standard card emulation and MCA/MSC. Confirm representative retail consoles
and board variants before broadening compatibility claims. A cross-build
only verifies compilation and linking.
