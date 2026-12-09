# ds3switch

Homebrew (`.nro`) for a Nintendo Switch / Switch Lite running Atmosphere. Over USB-C,
the Switch acts as a Sony **DualShock 3**, so a PS3 accepts it as a wired controller,
PS button included (for example to get through PS3 **Safe Mode**).

Status: **works with a PS3** using the `Full+High+Super` speed setting and the
`explicit` status stage, which are now the defaults. The app still shows a
detailed on-screen log and also writes it to the SD card.

## Build

Requires [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the `switch-dev` group
(devkitA64 + libnx).

```sh
make              # -> ds3switch.nro
make USE_HS=0 EXPLICIT_STATUS=0   # start-screen defaults: "Full only" + "auto"
make test         # host unit tests with plain gcc (no devkitPro needed)
```

On Windows, run these from the devkitPro MSYS2 shell, in a folder whose path has no
spaces (the libnx Makefile does not handle them).

## Install

Copy `ds3switch.nro` to `sdmc:/switch/ds3switch/ds3switch.nro`. Launch it from the
Homebrew Menu. Applet mode (Album) works. Title-override mode (hold R while
launching a game) also works and additionally disables auto-sleep.

## Usage

1. Start the app and press **A**. The start screen also has three debug options
   (see below), but the defaults are the ones confirmed to work.
2. Plug the Switch into a PS3 USB port (USB-C to USB-A cable/adapter that carries data).
3. Watch the screen. A good session looks like:
   `USB state: ... -> Configured`, several `GET_REPORT` lines (F2, F5, EF/F8...), then
   `*** PS3 ACCEPTED US: input streaming ON ***`.
4. Click **both sticks in together** = PS button.
5. Optional: **ZL + ZR + Minus** turns the screen off. The Switch stays awake and keeps
   working as a controller. Press the same combo again to turn it back on.
6. Exit with **ZL + ZR + Plus**. This also turns the screen back on.

Don't let the Switch sleep (and don't press its power button). It turns USB-C off
when it sleeps. Turning the screen off with the shortcut is not sleep: it only
switches the backlight off.

### Mapping

| Switch | DS3 |
|---|---|
| D-pad | D-pad |
| B / A / Y / X | Cross / Circle / Square / Triangle |
| L / R | L1 / R1 |
| ZL / ZR | L2 / R2 |
| Minus / Plus | Select / Start |
| Stick clicks | L3 / R3 |
| Sticks | Sticks |
| **Both stick clicks together** | **PS** (L3/R3 are not sent then) |
| HOME, Capture | unchanged (normal Switch behaviour) |
| ZL + ZR + Minus | screen off / on (not sent to the PS3) |
| ZL + ZR + Plus | quit the app (not sent to the PS3) |

The mapping is the `BUTTON_MAP` table at the top of `source/main.c`, and the
combos are the `PS_COMBO`, `SCREEN_COMBO` and `EXIT_COMBO` defines below it.

### Start screen options

| Key | Option | Why |
|---|---|---|
| X | **Speeds**: `Full+High+Super` (default) / `Full only` | `Full+High+Super` registers descriptors exactly like libnx's own `usbComms` and is the setting confirmed with a PS3. `Full only` mimics a real DS3. |
| Y | **Status stage**: `explicit` (default) / `auto` | How control transfers are completed in `usb:ds` is undocumented. `explicit` sends a zero-length status packet after every data stage, and is the setting confirmed with a PS3. `auto` sends one only for requests without data (SET_IDLE, etc.). |
| R | **Stream before F4**: `no` / `yes` | Normally input reports start only after the PS3 sends `F4 42 02/0C`. `yes` streams right away. Useful if the PS3 never sends F4. |

Change one option at a time and keep the log from each attempt.

## Reading the screen / log

- **USB state / speed**: live `usb:ds` state. *Configured* means the host finished enumeration.
- **Streaming**: ON after the PS3's F4 command. This is the moment the PS3 accepted the pad.
- **Unhandled**: requests we stalled. **If this is not 0, that is the first thing to look at.**
  The log shows the full setup packet (`bmRequestType bRequest wValue wIndex wLength`).
- **last control requests**: the last 12 requests and our answer: `IN n` (data sent),
  `OUT n OK [bytes]`, `ACK`, `STALL`, with result codes.
- Everything is appended to `sdmc:/switch/ds3switch/log.txt`, including hex dumps of
  each reply.

## Test plan

1. **Host tests:** `make test` (or `gcc -std=c99 -Isource source/ds3.c test/test_host.c -o test_host && ./test_host`).
2. **PC enumeration:** start the app and plug the Switch into a computer.
   - Linux: `lsusb` must show `054c:0268 Sony Corp. Batoh Device / PlayStation 3 Controller`.
     `sudo lsusb -v -d 054c:0268` should show the HID interface and `Report Descriptor: (length is 148)`.
     The `hid-sony` driver will then send the F2/F4 requests, which is a good rehearsal for the PS3.
   - Windows: Device Manager / USBView should show "PLAYSTATION(R)3 Controller".
3. **PS3:** Safe Mode (hold power until the second beep, then a third) asks you to connect a
   controller and press PS. Plug in, wait for `streaming ON`, click both sticks in.

## Files

```
Makefile            devkitA64/libnx build (+ `make test`)
gen.py              extracts descriptor + EEPROM tables from droidshock3 sources
source/ds3_tables.h generated by gen.py (firmware 0x0C08, controllerType 0x04)
source/ds3.[ch]     portable protocol logic: GET/SET_REPORT, EEPROM, input report, request routing
source/main.c       libnx glue: usb:ds, pad mapping, console UI, log file
test/test_host.c    host unit tests
```

Regenerate the tables with `python gen.py <path to droidshock3 checkout> source/ds3_tables.h`.

## Risks and unknowns

- **`usb:ds` and these descriptors.** Confirmed with a PS3 using `Full+High+Super` and the
  `explicit` status stage. `Full only` and `auto` are kept as options but were not the
  working combination.
- **Config descriptor.** The usb sysmodule builds the configuration descriptor itself. The
  reference's "self-powered, remote wakeup, 500 mA" attributes cannot be set from
  `usb:ds`, so the PS3 sees whatever Horizon reports.
- **Who answers GET_DESCRIPTOR(Report).** The app answers it if `usb:ds` forwards it. If the
  sysmodule handles or rejects it, the host never gets the report descriptor. The
  log shows whether the request arrives.
- **Interval.** A real DS3 uses a 1 ms interval at full speed. We use 8 ms like the reference.
  If the PS3 is picky, change `bInterval` and `REPORT_INTERVAL_NS` in `main.c`.
- **Capture button.** Reading Capture from homebrew did not work on the tested Switch Lite,
  so PS is mapped to both stick clicks and Capture keeps its normal function.
- **Screen off.** The shortcut uses the `lbl` (backlight) service and falls back to
  `appletSetLcdBacklightOffEnabled`. The log says which one was used. If the app ever
  crashes with the screen off, press the power button twice (sleep, then wake) to get it back.
- **Safe Mode.** It may still reject an emulated pad. The reference project reports
  working with a PS3, but not specifically in Safe Mode.
- **Sleep / power.** The Switch turns USB-C off when it sleeps. The app requests no
  auto-sleep, and the screen-off shortcut does not sleep. The PS3 supplies only 100 mA before configuration, which does
  not matter because the Switch runs on its battery.
- Not implemented: rumble/LEDs (output reports are only stored/logged), motion sensors
  (neutral values), Bluetooth, multiple controllers.

## Credits

- **[GuillaumeMCK/droidshock3](https://github.com/GuillaumeMCK/droidshock3)** by MUCWICKI Guillaume
  (MIT). This project would not exist without it. Everything DualShock 3-specific comes
  from droidshock3: the button mapping and bit layout, the input report format, the HID
  report descriptor, the feature reports and the EEPROM contents. This project ports its
  `ffsds3` and `protocol` packages to C.
- `usb:ds` usage pattern from libnx's `usb_comms.c` ([switchbrew/libnx](https://github.com/switchbrew/libnx)).

License: MIT, see [LICENSE](LICENSE).
