# USB Interfaces

[← Back to README](../README.md)

## USB Modes

The **USB Mode** submenu offers **Normal** (normal operation with CDC serial), **PS3** (Sony PS3 Memory Card Adaptor emulation), **DevLink** (on firmware built with [DevLink](devlink.md)), and **Mass** (microSD mass storage). Normal, PS3 and DevLink persist through the `USBMode` setting. Mass is temporary: ejecting restores the selected normal profile, and reboots never retain Mass.

<img src="images/gui/menu-usb-mode.png" width="256" alt="USB Mode menu with Normal, PS3 and Mass">

## USB Mass Storage

> [!CAUTION]
> The RP2040's USB 1.1 Full Speed link is limited to 12 Mbit/s before protocol and SD-card overhead, so file transfers are substantially slower.

Select **USB Mode → Mass** in the device menu or enter `set mode mass` in the serial terminal to access the entire microSD card from a computer. Card emulation stops while the USB icon is displayed, and buttons are ignored. Eject the drive on the computer to return to normal operation; suspension, inactivity, and unplugging are not eject events.

<img src="images/gui/usb-storage.png" width="256" alt="USB storage screen">

CDC remains available in Mass mode, with `help` and `version` commands. Commands that access files or change device state are rejected while storage owns the card. USB re-enumerates on entry and exit, so reopen the serial terminal when changing sessions. On exit the firmware remounts the card and restarts the previous console mode and USB profile.

The firmware ignores 1200-baud reset requests and rejects picotool resets while Mass or MX4SIO owns the microSD card. Eject the Mass drive or leave MX4SIO before using either reset method.

## General: USB-CDC Command Interface

Select **USB Mode → Normal** to use the USB-CDC serial interface, which accepts simple text commands. This can be used to change cards, channels, modes, PS2 variants, or to reboot the device without using the on-device controls.

Commands are lowercase and submitted with Enter:

```text
help
version
reset bl
reset dev
channel up
channel down
set channel <idx>
card up
card down
set card <idx> [channel <idx>]
set game <id> [channel <idx>]
set mode <ps1|ps2|normal|mca|mass>
set mode devlink [ps1|ps2]
set mode mx4sio
set variant <retail|proto|conquest|arcade>
```

`reset bl` resets to the bootloader. `reset dev` restarts the firmware. Card, channel, and game commands affect the currently active mode. `ps1` and `ps2` set the Boot Mode; `normal`, `mca`, `mass` and `devlink` set the USB Mode. Setting a PS2 variant also switches the device to PS2 mode. On firmware built with DevLink support, `set mode devlink` selects the [DevLink](devlink.md) USB mode, which adds a second USB serial port for DevLink data and stays set until `set mode normal` or `set mode mca`.

On builds with [MX4SIO](gui.md#experimental-mx4sio-readwrite), `set mode mx4sio` enters the saved read/write SD mode from the Normal USB profile. `set mode normal` leaves MX4SIO and restores memory-card emulation. While MX4SIO owns the card, the terminal accepts `help`, `version`, and the return command.

## General: USB PS3 Memory Card Adaptor Emulation

**PS3 MCA** mode presents the currently selected PS1 or PS2 card over USB as a Sony PS3 Memory Card Adaptor, allowing compatible software to access the emulated card. Select the card and channel using the device controls, and select PS1 or PS2 mode as appropriate.

Select **USB Mode → PS3** for adaptor emulation or **USB Mode → Normal** for normal operation. These correspond to `USBMode=PS3` and `USBMode=Normal` in the `[General]` section of the settings file. The serial command interface is unavailable while PS3 MCA mode is enabled.
