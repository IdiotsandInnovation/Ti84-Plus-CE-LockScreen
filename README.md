# Ti84-Plus-CE-LockScreen

A color lock screen for the TI-84 Plus CE, written in C with eZ80 assembly helpers
([CE C toolchain](https://github.com/CE-Programming/toolchain)).

## Features

- Gradient lock screen with a large clock, the date, a battery meter and a padlock icon
- Passcode of 4–16 keys, which you set yourself and can change later: digits, letters,
  operators, arrows and so on (any key except `ENTER`, `DEL`, `CLEAR`, `2nd`, `ALPHA`, `ON`)
- The passcode box shows one dot per digit typed and never shows how long the passcode is
- `2nd` then `ON` turns the calculator off. Pressing `ON` again wakes it straight into the lock screen.
- Passcode is stored as a salted hash in an archived appvar (`LockScr`), never as plain text
- The dots shake on a wrong guess; after 5 wrong guesses input is locked out for 30 s,
  and each further round of 5 doubles the wait (up to 8 min)
- After 1 minute with no key pressed the screen dims (any key brightens it again), and
  after 3 minutes the calculator turns off. `ON` wakes it into the lock screen.
  This works on the lock screen, the setup screens and the settings menu. Turning off
  from the settings menu also locks.
- **Always-On Display** (in settings): after 1 minute the lock screen dims to a minimal
  clock face (time and date on black) and stays on. It turns off only with `2nd`, `ON`.
  The clock face uses the LCD's 1-bit-per-pixel mode, so the CPU can drop from 48 to
  6 MHz without garbling the picture. Any key brings back the full lock screen.
  Its look is customizable (settings → Always-On Display → `ENTER`): clock size, background
  (black by default; the text is always white), position, brightness, which items to show (name, date, battery, "Locked"), and a preview. An unlocked settings menu left alone for 3 minutes
  locks itself instead of turning off.
- A name of up to 20 characters shown under the clock (settings → Name). Type with the
  calculator's ALPHA letters; `ALPHA` switches between ABC, abc and 123, `0` is a space.
- USB host ("power bank") mode with `ALPHA`, `ON`: with an OTG adapter in the calculator's
  USB port, a connected device draws power from the calculator. A USB icon next to the
  battery shows the state: white = waiting, green = powering a device, grey = no OTG
  adapter (an ordinary cable makes the calculator the device, so no power goes out),
  red = overcurrent. Needs the USBDRVCE library (part of the CE C libraries).
- Settings menu after unlocking: 7 color themes, 12/24-hour clock, always-on display,
  change or remove the passcode
#### Note: The calculator can output very little power (Like 500mAh MAX). Don't expect it to be able to charge your phone or even power your Arduino.

## Screens
<img src="Lockscreen.png" alt="Lockscreen">
<img src="always-on.png" alt="Always on screen">
<img src="always-on-menu.png" alt="Always-on settings menu">
<img src="settings.png" alt="Settings Menu">

## Usage

| Key | Lock screen | Settings |
| --- | --- | --- |
| any other key | type a passcode key | |
| `DEL` | erase a digit | |
| `CLEAR` | clear the entry | exit to the OS |
| `ENTER` | unlock | select |
| `2nd`, `ON` | turn off (wakes locked) | turn off (wakes locked) |
| `ON` | show the always-on clock face, which stays up (no auto-off) until `ON` or any key | lock and show the clock face |
| `ALPHA`, `ON` | USB host (power bank) mode on/off | same |
| arrows | | move / change the theme and clock format |

1. Run `prgmLOCK`. On the first run it asks for a new passcode twice.
2. The settings menu opens. Choose **Lock Now** to lock, or **Exit to OS**.
3. Run `prgmLOCK` again whenever you want to lock the calculator.

## Building

```sh
make            # produces bin/LOCK.8xp
make lite       # produces bin/LOCKLITE.8xp: "Lock-Lite", blocky font only, no Font setting
```

Send `bin/LOCK.8xp` to the calculator with TI Connect CE or TiLP. It's built to go straight
into archive, so it survives a RAM reset (the saved passcode in `LockScr` is archived too).
The calculator also needs the [CE C libraries](https://github.com/CE-Programming/libraries/releases)
(`clibs.8xg`). On OS 5.5 and later, assembly programs only run after a jailbreak such as
[arTIfiCE](https://yvantt.github.io/arTIfiCE/), usually launched from a shell like Cesium.

## Source layout

- `src/main.c`: UI, passcode setup, lock loop and settings (graphx and fileioc)
- `src/lowlevel.asm`: hand-written eZ80 routines:
  - `lock_hash`: 24-bit rotate/xor/add hash, run for 200 rounds over the salt and digits
  - `lock_wipe`: zeroes typed digits in RAM
  - `lock_pack_1bpp`: packs an 8 bpp frame into 1 bpp in place for the always-on clock face
  - `lock_power_off`: calls the boot code's `boot_TurnOff` (backlight power cut, LCD panel
    asleep), drops the CPU to 6 MHz, masks every interrupt except ON and halts it until ON
    is pressed, then
    calls `boot_TurnOn` and restores the program's display settings

## Limitations

This lock keeps casual users out. It doesn't make the calculator secure:

- It only locks while the program is running, so you start it yourself. It doesn't start at power-on.
- The reset button on the back (or pulling the batteries) ends the program. (I mean, you could physically disable the reset button)
- Anyone with a computer link cable can delete the `LockScr` appvar, but them reading the var won't expose your passcode, as it is encrypted. Additionally file transfer will not work while the program is running.

## Licensing and Credits:
You are free to redistribute, modify, adapt, or use this program as long as you follow the guidelines of the CC-BY-SA 4.0 license:
- Give credit to the author of the work (me)
- Any redistributions, modifications, adaptations, etc. must be shared under the same terms.

<a href="https://github.com/IdiotsandInnovation/Ti84-Plus-CE-LockScreen">Ti84 Plus CE Lockscreen</a> © 2026 by <a href="https://bobbyreichert.pages.dev">Idiots and Innovation</a> is licensed under <a href="https://creativecommons.org/licenses/by-sa/4.0/">CC BY-SA 4.0</a><img src="https://mirrors.creativecommons.org/presskit/icons/cc.svg" alt="" style="max-width: 1em;max-height:1em;margin-left: .2em;"><img src="https://mirrors.creativecommons.org/presskit/icons/by.svg" alt="" style="max-width: 1em;max-height:1em;margin-left: .2em;"><img src="https://mirrors.creativecommons.org/presskit/icons/sa.svg" alt="" style="max-width: 1em;max-height:1em;margin-left: .2em;">
