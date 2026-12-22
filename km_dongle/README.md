# km_dongle

An open receiver for Bluetooth LE keyboards, in the style of Logitech's Bolt
receiver. It runs on an nRF52840 Dongle, connects to the keyboard over
Bluetooth, and presents it to the PC as an ordinary USB keyboard. The PC needs
no Bluetooth and no software, so the keyboard also works in the BIOS.

It is not compatible with Logitech's Bolt protocol; it works with standard
Bluetooth LE HID keyboards. It was developed against an HHKB Professional
Hybrid Type-S.

## Status

Working on hardware:

- typing on the PC and in the BIOS;
- media keys (volume, mute, eject and so on);
- pairing with a passkey, without any software on the PC;
- up to four remembered keyboards, one connected at a time;
- reconnecting on its own after power-up or reflashing;
- waking the PC from sleep.

Not yet tested on hardware: the release build (it compiles; the tests above
used the development build).

## Hardware and tools

- nRF52840 Dongle (PCA10059). No debug probe is needed; flashing goes through
  the dongle's USB bootloader.
- nRF Connect SDK v3.4.3 (Zephyr 4.4.2), expected in `ncs/` (not tracked).
- Linux, with `nrfutil` and its `nrf5sdk-tools` subcommand.

`doc/setup_guide.pdf` takes you from a factory-fresh dongle to a running
build, and explains each step.

## Build and flash

From `km_dongle/ncs/`, with the Python environment active:

```
west build -b nrf52840dongle/nrf52840 -d ../build-app ../app
```

Press the dongle's RESET button to enter the bootloader, then:

```
../scripts/flash.sh ../build-app/app/zephyr/zephyr.hex
```

The development build includes a USB serial console for logs:

```
python -m serial.tools.miniterm --raw /dev/ttyACM0 115200
```

For a build without the console, which the PC sees as a keyboard only:

```
west build -p -b nrf52840dongle/nrf52840 -d ../build-release ../app \
    -- -DEXTRA_CONF_FILE=release.conf
```

## Using it

To pair a keyboard:

1. Click into a text field on the PC.
2. Hold SW1 for three seconds until the blue LED blinks, then let go.
3. Put the keyboard into pairing mode.
4. The dongle types six digits into the text field. Type the same digits on
   the new keyboard and press Enter, within 30 seconds.

| Signal or control       | Meaning                                    |
|-------------------------|--------------------------------------------|
| Green LED on            | A keyboard is connected                    |
| Blue LED blinking       | The pairing window is open (60 seconds)    |
| Red LED on for a second | All keyboards have been forgotten          |
| SW1 held for 3 s        | Open the pairing window to add a keyboard  |
| SW1 held for 10 s       | Forget all keyboards                       |
| RESET                   | Restart into the bootloader for flashing   |

After an accidental press of RESET, unplug the dongle and plug it back in.

## Layout

| Path                   | Contents                                          |
|------------------------|---------------------------------------------------|
| `app/`                 | The firmware                                      |
| `app/src/main.c`       | Bluetooth side: scanning, pairing, button, LEDs   |
| `app/src/media_keys.c` | Finds and translates the keyboard's media keys    |
| `app/src/usb_kbd.c`    | USB side: the two HID interfaces                  |
| `app/release.conf`     | Extra configuration for the release build         |
| `scripts/flash.sh`     | Packages a build and sends it to the bootloader   |
| `doc/setup_guide.pdf`  | Setup, usage and troubleshooting                  |
| `doc/callgraph.pdf`    | How the functions call each other                 |

## Known limits

- One keyboard is connected at a time.
- Lock LEDs (Caps Lock and so on) are not sent back to the keyboard.
- Ordinary keys are expected in report 1 in boot-keyboard layout, as the HHKB
  sends them. Another keyboard may need a translation step.

## Licence

GPL-3.0, see `LICENSE` in the repository root.
