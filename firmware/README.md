# Firmware — Waveshare ESP32-S3-Touch-AMOLED-2.16 (plus the C6 sister board and the P4 5-inch)

The board is optional. The menu bar app works on its own; this is for putting
the mascot on a little screen on your desk.

**If you only want to flash it, you do not need any of this.** Run `./flash.sh`
from the repository root: it pulls a prebuilt binary and writes it with tools
that come from PyPI, no ESP-IDF involved. This document is for changing the
firmware.

## Hardware

**ESP32-S3-Touch-AMOLED-2.16** — ESP32-S3R8 (8MB octal PSRAM, 16MB flash),
CO5300 AMOLED 480×480 over QSPI, CST9217 touch, QMI8658 accelerometer, AXP2101
power management, native USB.

Power: USB-C, or a 3.7V lithium battery on the 2-pin MX1.25 connector.

> **Polarity.** The connector is keyed and only goes in one way, but battery
> manufacturers do not agree on which wire goes to which pin. Check the silk
> screen for `+` and confirm the red wire lands on it **before** plugging it
> in. Reversed, it damages both the board and the cell.

## Prerequisites

ESP-IDF **v5.5 or newer** — Waveshare's BSP declares `idf: ">=5.5"` and will
not build on 5.4.

```bash
git clone -b v5.5 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3      # esp32c6 for the C6 board
source ~/esp/esp-idf/export.sh
```

The asset generator imports `pypng` from inside IDF's own venv, and it is not
part of IDF's requirements. Without it the build stops at "Build assets binary"
with `ModuleNotFoundError: No module named 'png'`:

```bash
~/.espressif/python_env/idf5.5_py3.9_env/bin/python -m pip install pypng
```

## Before flashing: keep the factory firmware

The board ships with a Waveshare demo you cannot get back afterwards. The
`./flash.sh` flow offers to save it for you; by hand it is:

```bash
esptool.py --chip esp32s3 -p /dev/cu.usbmodem* read_flash 0 0x1000000 backup/waveshare-factory-16MB.bin
```

Use the default speed. The board's USB is native (there is no bridge chip), so
`--baud 921600` buys nothing and provokes failures mid-read.

## Build and flash

```bash
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

With a local build present in `firmware/build/`, `./flash.sh` uses yours
instead of downloading a release — which is the fast path while developing.

If the board does not show up under `/dev/cu.*`, check that the cable carries
data — plenty of USB-C cables only charge. If it does not enumerate, there is
nothing to flash.

## Provisioning WiFi and the token

Credentials never live in the source: they go straight into the NVS partition.

```bash
/usr/bin/python3 ../bridge/provision_wifi.py
```

It asks for the network, the password (which does not appear on screen) and
writes the token the bridge requires alongside them. This does not need
ESP-IDF either. After that you can close the network:

```json
// ~/.wisp/config.json
"require_token": true
```

The board only does **2.4GHz**. A 5GHz-only network will not connect, correct
password or not.

## How the board finds the Mac

It looks for the `_wisp._tcp` mDNS service, which the bridge publishes. That
does not depend on the machine's name — macOS renames the computer on its own
when it detects a conflict on the network, and a board pinned to a hostname is
orphaned when that happens. As a fallback it still tries the hostname stored
in NVS.

## Use

- **Swipe sideways** — usage and limits panel
- **Turn the device** — the image rotates with it, via the accelerometer
- **No active session** — clock and weather forecast

## Implementation notes

Two non-obvious decisions, measured rather than assumed:

**16-line buffer.** `bsp_display_start()` hardcodes 50 lines, which makes the
SPI driver allocate a 48KB bounce buffer in internal RAM. Without WiFi it
fits; with the network stack up there is little left and it turns into
`ESP_ERR_NO_MEM` in the middle of a draw. At 16 lines the ceiling drops to
15KB and the screen draws again with the network up — a stable 66fps.

**Rotation in hardware.** LVGL's `lv_display_set_rotation()` requires DIRECT
or FULL render mode, and we run PARTIAL because of the item above — it only
logged a warning and rotated nothing. Rotation uses the panel's MADCTL
instead, which costs zero CPU. Touch has to rotate with it, or taps land in
the wrong place.


## The C6 board

There is a sister board — **ESP32-C6-Touch-AMOLED-2.16** — with the same
panel, touch, IMU and PMIC, but a different MCU. This firmware builds for it
too:

```bash
idf.py set-target esp32c6
idf.py build
```

`./flash.sh` picks the chip up from the build's own `flasher_args.json`, so
flashing is the same command. What it will NOT do is download a release: the
published binary is Xtensa and the C6 is RISC-V, so on that board you build
locally or you get nothing.

### What differs, and why it is not just a recompile

**No PSRAM.** The C6 has no interface for it. 512KB of SRAM is all there is,
shared by WiFi, lwIP, the LVGL buffer and the SPI DMA. That inverts one
decision: on the S3 the LVGL buffer could live in PSRAM and every flush paid
for a bounce buffer in internal RAM, which is what pushed `ALTURA_BUFFER` down
to 4 lines. Here the buffer is already where DMA reads, so it is 40 lines
(38KB, against 127KB of internal RAM free with the display up) and 12 flushes
per frame instead of 120.

**No BSP.** `waveshare/esp32_s3_touch_amoled_2_16` declares
`targets: [esp32s3]` and has no C6 counterpart in the registry.
`components/bsp_c6_amoled_216` reimplements the nine symbols this firmware
actually uses — same names, same signatures — so `main.c` and `ui.c` compile
unchanged. It registers itself empty on any other target, and the S3 BSP is
gated behind `rules: if target == esp32s3`, so an S3 build is byte-for-byte
what it was.

**The panel has no reset pin and no backlight pin.** Power for the AMOLED is
the AXP2101's ALDO3 rail, and "resetting the panel" means cycling it. Skip that
and the screen stays black with the firmware happily running — the classic
symptom of a bad port on this board.

**Less flash-mapping address space.** `esp_mmap_assets` maps the whole
partition and checks `spi_flash_mmap_get_free_pages()` first. The 7MB
`storage` partition fails that check on the C6; the firmware survives (it falls
back to the vector mascot) but the artwork never shows up. `partitions.esp32c6.csv`
uses 2MB, which the 1.3MB of mascots fit into with room to spare.

**Use `esp_lcd_co5300`, not `esp_lcd_sh8601`.** Waveshare's own C6 example uses
the sh8601 driver, and it works — but it answers `ESP_ERR_NOT_SUPPORTED` to
`swap_xy`, and the accelerometer rotation here is built on
`esp_lcd_panel_swap_xy()` + `mirror()`. With co5300 the S3's init table works
byte for byte, MADCTL base `0xA0` included — which matters, because
`aplicar_rotacao()` is calibrated against exactly that value.

**Buttons move, and one of them is not a GPIO.** GPIO 0 — the left button on
the S3 — is the display's QSPI clock on the C6, and GPIO 16 is the IMU's INT1,
so neither could be reused. This board has BOOT on 9 and KEY on **GPIO 10**;
every source, including Waveshare's own example config, says GPIO 18, where no
button exists. And the middle button is the PWR, wired to the AXP2101's PWRON
pin: it arrives as an interrupt bit in the PMIC, with no GPIO to read at all.

### board.h

Board differences live in `main/board.h` and nowhere else: pins, memory, how a
sensor is mounted. `main.c` and `ui.c` have no `#if CONFIG_IDF_TARGET_*` in
them.

That split exists for a reason beyond tidiness. While each difference lived
where it showed up, interface changes kept getting tied to a target, and the
same improvement had to be made twice or existed on only one board. Layout,
fonts and colours are common code; only hardware facts are per-board. Where the
SPACE differs — the P4's 1280x720 against 480x480 — `ui.c` decides by the canvas
size LVGL reports, not by the chip.

Reading the middle button is the one behavioural difference the header carries,
through `BOARD_BTN_MEIO_VIA_PMIC`: three GPIOs on the S3 (the middle one at
inverted polarity — it rests at 0 and rises), an interrupt bit on the C6.

### Editing sdkconfig

`sdkconfig.defaults` holds what every board shares; `sdkconfig.defaults.esp32s3`,
`.esp32c6` and `.esp32p4` hold the rest. ESP-IDF applies the pair
automatically. The split is not cosmetic: `CONFIG_SPIRAM` and the
`ESP32S3_*_CACHE` options do not exist in the C6's Kconfig at all.

If you edit any of those files after the first build, **delete `sdkconfig`** —
IDF does not reapply defaults over an existing one, and the change looks like
it was ignored.


## The P4 board

**ESP32-P4-WIFI6-Touch-LCD-5** — ESP32-P4 (revision v3.2 on the bench; dual-core
RISC-V at 400MHz, 32MB of PSRAM in the package), 32MB GigaDevice flash, HX8394
LCD 720×1280 over two-lane MIPI-DSI, GT911 touch, and an ESP32-C6 coprocessor
for WiFi over SDIO. No IMU, no PMIC, no battery, no general-purpose button. USB
goes through a CH343 serial chip, so it shows up as `/dev/cu.usbmodem*` like the
others, but RTS resets it cleanly.

```bash
idf.py set-target esp32p4
idf.py build
```

Same as the C6: no release to download, you build locally. Back up the factory
image first — it is 32MB here:

```bash
esptool.py --chip esp32p4 -p /dev/cu.usbmodem* read_flash 0 0x2000000 backup/waveshare-p4-lcd5-factory-32MB.bin
```

### What it shows

One screen instead of two pages, laid out with the user on the bench:

```
+-------------+--------------+--------------+
|   mascot    |    limits    |  clock       |
|   480x480   |  (up to 4)   |  weather     |
|             |              |  next meeting|
|             |   freshness  |  [>_][lock][cup]
+-------------+--------------+--------------+
| [cover] song / artist / progress   [<<] [>||] [>>] |  <- or Approve / Deny
+-------------------------------------------------+
```

The mascot sits in a 480×480 frame — the same size as the AMOLED screens, so its
whole layout is literally the same code. The limits show main and extra
together, nothing to swipe. The right column carries the addons the bridge lists
in `board_addons` (clock, weather, calendar), and the action buttons under them:
Terminal (`>_`, switches Orca to the session's own tab), Lock (sleeps the
display) and caffeinate (the cup — purple and steaming while the Mac is held
awake). The bottom band is the music — whatever macOS shows as Now Playing,
Spotify or YouTube alike — wide, with big buttons; when Claude Code
asks for a permission, the request takes the band with Approve and Deny, and
gives it back once answered. Clock and weather are always visible, which is why
this layout has no rest mode.

Which layout a board gets is decided in `ui_create()` by the canvas size, not
by the chip: anything with room for the 480 frame, two columns and the band
gets the single screen. Its extras come from the bridge only when the board
asks with `?dash=1`, so the 480x480 boards keep their lean payload.

### What differs, and why

**Rotation happens in software, once, at boot.** A DSI panel in video mode has
no MADCTL that swaps rows and columns, so the S3's trick is not available.
Instead `esp_lvgl_adapter` copies each rendered area into three PSRAM frame
buffers through the PPA, rotated (`TRIPLE_PARTIAL`: with `NONE` it refuses any
rotation), and LVGL is born 1280×720. The adapter cannot change rotation
afterwards, so it comes from NVS — `provision_wifi.py --rotation N`, default 90,
which is landscape with the USB cable on the right (checked on the bench). The
adapter does not rotate touch, so `main.c` derives the GT911's swap/mirror flags
from the same table the adapter uses — verified on the bench: the Spotify play
button works.

**The PPA's rotation is replaced by the CPU's.** With the single screen busy
enough (a progress bar redrawing every second), the PPA hung inside a rotation
and the screen froze for good — no crash, no reboot, the board simply stopped
polling. Espressif's patch for that (`bypass_mb_order`) stopped the hang but
then the rotated areas never reached the frame buffer. `components/esp_driver_ppa`
overrides IDF's driver and does that one operation on the CPU; its README has
the measurements.

**The LCD gets a saturation boost.** The same RGB that is vivid on the AMOLED
comes out washed on this IPS panel. `BOARD_COR_SATURACAO` (140%) is applied
through a 64K-entry RGB565 lookup table on every flushed area; greys, white and
black do not move.

**WiFi is the C6.** `esp_hosted` + `esp_wifi_remote` forward every `esp_wifi_*`
call over SDIO, so `main.c`'s WiFi code is untouched. The versions are pinned to
what Waveshare validated against the slave image the C6 ships with (1.4.* and
0.14.* for IDF below 6.0). The SDIO pins are esp_hosted's defaults for the P4
— CLK 18, CMD 19, D0–D3 14–17, slave reset 54, 4-bit at 40MHz — confirmed in the
boot log rather than assumed.

**Internal RAM is the constraint, not PSRAM.** About 270KB of internal heap
remain after the 256KB L2 cache, and esp_hosted takes its receive buffers from
there (internal + DMA). The P4 defaults push LVGL's objects and lwIP to PSRAM
and take LVGL out of IRAM; without that the board associated to the AP and then
died in `sdio_rx_get_buffer`.

**The bootloader starts at 0x2000**, so it has 0x6000 bytes before the
partition table at 0x8000. It measured 192 bytes too many at the default log
level; the P4 defaults lower it to WARN rather than move the table, because NVS
has to stay at 0x9000 for provisioning.

**The backlight is a PWM pin** (GPIO26). This BSP's brightness init leaves it at
duty 0 — a black screen with the firmware running — where the AMOLED BSPs turn
the panel on at 100%. `main.c` sets 100% explicitly for all three.
