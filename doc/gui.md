# Display and Menus

[← Back to README](../README.md)

The screenshots on this page are rendered from the firmware's GUI code (see [Updating the screenshots](#updating-the-screenshots)).

## Boot Splash

<img src="images/gui/splash.png" width="256" alt="Boot splash with the firmware version in the bottom right corner">

The splash screen is shown while the device starts. With the default splash image, the firmware version is printed in the bottom right corner; nightly builds show `NIGHTLY` followed by the commit. A [custom splash image](customization.md#general-splash-screen-13) is shown without it. Debug builds also show a `D` in the bottom left corner.

## Main Screen

| PS2 | PS2 with PS3 USB mode |
| --- | --- |
| <img src="images/gui/main-ps2.png" width="256" alt="Main screen in PS2 mode"> | <img src="images/gui/main-ps2-mca.png" width="256" alt="Main screen in PS2 mode with the PS3 USB mode badge"> |
| **PS2 without CIV** | **PS1** |
| <img src="images/gui/main-ps2-nociv.png" width="256" alt="Main screen in PS2 mode without civ.bin"> | <img src="images/gui/main-ps1.png" width="256" alt="Main screen in PS1 mode"> |

The top line shows the state of the emulated card:

- **Left:** a memory card icon followed by the card size. If no valid CIV is installed in PS2 mode, an exclamation mark card and `noCIV` are shown instead (see [Read CIV.bin](#ps2-settings)).
- **Right:** the console mode (PS1 or PS2 logo). Prototype, Arcade and Conquest variants show `PRO`, `COH` or `SC2` instead of the PS2 logo. The `MCA` badge appears when the USB mode is **PS3**.

Below it, **Card** shows the card number, folder name or game ID, and **Chan** shows the channel. The next line shows the channel name or the game title, scrolling if it is too long. The bottom line shows what a short press does. By default, a short press on the left or right button selects the previous or next channel, and holding it selects the previous or next card. Pressing both buttons together opens the menu.

## Loading a Card

<img src="images/gui/card-loading.png" width="256" alt="Card loading screen with progress bar">

While a card is being loaded from or created on the SD card, the progress and transfer speed are shown. The main screen returns once the card is ready.

## Menu

Press both buttons together on the main screen to open the menu, and again to close it. In the menu:

- **Short press left / right:** move the selection up / down.
- **Hold right:** open or change the selected entry.
- **Hold left:** go back to the previous page.

The title of a page stays at the top while its entries scroll.

Entries show their current value on the right. Entries that open another page without a value show `>`. On pages with a list of choices, the current choice is marked with `>` and selected when the page opens; picking a choice returns to the previous page.

| Main menu | Main menu, scrolled |
| --- | --- |
| <img src="images/gui/menu-main.png" width="256" alt="Main menu"> | <img src="images/gui/menu-main-scrolled.png" width="256" alt="Main menu scrolled to Info"> |

### Boot Mode and USB Mode

| Boot Mode | USB Mode |
| --- | --- |
| <img src="images/gui/menu-boot-mode.png" width="256" alt="Boot Mode page"> | <img src="images/gui/menu-usb-mode.png" width="256" alt="USB Mode page"> |

**Boot Mode** shows the saved console mode and lets you select PS1 or PS2. **USB Mode** shows the current USB profile, including when a serial command changes it. Select **Normal**, **PS3**, **DevLink** (on firmware built with it), or **Mass** when available. In DevLink, the Boot Mode selects the console bus. See [USB interfaces](usb.md).

### Tap action

Hold the right button on **Tap action** to switch between **Chan** (tap to change channel, hold to change card) and **Card** (tap to change card, hold to change channel). The selection applies to the main screen in both console modes and is saved on the device.

### PS1 Settings

<img src="images/gui/menu-ps1-settings.png" width="256" alt="PS1 Settings page">

**Autoboot**, **Game ID** and **Combos** are toggled by holding right. See [PS1 features](features.md#ps1-bootcard-mechanics) and [Card Switch Controller Combo Support](features.md#ps1-card-switch-controller-combo-support).

### PS2 Settings

| PS2 Settings | Variant |
| --- | --- |
| <img src="images/gui/menu-ps2-settings.png" width="256" alt="PS2 Settings page"> | <img src="images/gui/menu-ps2-variant.png" width="256" alt="Variant page"> |
| **Read CIV.bin** | **Default Size** |
| <img src="images/gui/menu-civ.png" width="256" alt="Read CIV.bin page"> | <img src="images/gui/menu-ps2-size.png" width="256" alt="Default Size page"> |

- **Variant** selects the console variant, see [Developer, Arcade and Prototype PS2s](features.md#ps2-support-for-developer-arcade-and-prototype-ps2s).
- **Autoboot** and **Game ID** are toggled by holding right, see [Game ID Switching](features.md#ps2-game-id-switching).
- **Read CIV.bin** installs `civ.bin` from the SD card. Select **Deploy** to start; the result is shown on the page.
- **Size** sets the size of newly created cards. Sizes above 8 MB are marked with `*`, see [1-128 MB Card Size Support](features.md#ps2-1-128-mb-card-size-support).

### Display

| Display | Contrast |
| --- | --- |
| <img src="images/gui/menu-display.png" width="256" alt="Display page"> | <img src="images/gui/menu-display-contrast.png" width="256" alt="Contrast page"> |
| **Reset Splash** | |
| <img src="images/gui/menu-display-reset-splash.png" width="256" alt="Reset Splash page"> | |

- **Auto off** and **Dim after** set the time without button presses after which the display turns off or dims.
- **Contrast** stays open after a choice so the levels can be compared.
- **Flip** rotates the display and buttons by 180°.
- **Reset Splash** removes a [custom splash image](customization.md#general-splash-screen-13) so the built-in one is shown again from the next start. Select **Reset** to confirm.

### Info

<img src="images/gui/menu-info.png" width="256" alt="Info page">

Shows the firmware version and commit, whether it is a debug build, and the manufacturer ID, OEM ID and manufacturing date of the SD card. The SD information is read when you open Info and shows `N/A` when unavailable.

## Updating the Screenshots

The screenshots are generated by compiling the GUI code on the computer with stubbed hardware and rendering each screen:

```sh
misc/gui-screenshots/render.sh
```

This writes the images to `doc/images/gui/`. It requires a C compiler and Python 3. The screens and the example data shown are defined in `misc/gui-screenshots/sim.c`.
