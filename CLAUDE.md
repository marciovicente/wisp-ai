# Working on this fork

Read this before touching the firmware. It is the shortest path to not
rediscovering things the hard way — every trap below cost real time, and most of
them fail in a way that looks like something else.

This fork adds the **ESP32-C6-Touch-AMOLED-2.16** and the
**ESP32-P4-WIFI6-Touch-LCD-5** alongside the original
**ESP32-S3-Touch-AMOLED-2.16**. All three are supported and all three must keep
building.

## The one rule

> **Board differences go in `firmware/main/board.h`. Style differences do not
> exist.**

The two AMOLED boards are sister products with the same 480x480 panel, touch,
IMU and PMIC. The P4 board shares none of that but the touch: a 720x1280 MIPI-DSI
LCD, no IMU, no PMIC, WiFi through an onboard C6. Still nothing about the
interface depends on the chip — `ui.c` picks the layout from the **screen size
LVGL reports**: a 480x480 canvas gets the two swipeable pages, a canvas with room
for everything gets the single screen. Never from the target.

`main.c` and `ui.c` contain **zero** `#if CONFIG_IDF_TARGET_*`. Keep it that
way. If you are about to add one, ask which of these it is:

- a hardware fact (a pin, a memory limit, how a sensor is mounted, how the panel
  takes pixels) → `board.h`;
- anything about layout, fonts, colours, spacing → common code, every board,
  keyed to the canvas size when the space differs.

This existed as scattered `#if`s once, and the cost was not ugliness: interface
work kept getting tied to a target, so the same improvement had to be made twice
or existed on only one board.

## Build and flash

```bash
. ~/esp/esp-idf/export.sh          # ESP-IDF 5.5+
cd firmware
idf.py set-target esp32c6          # or esp32s3, esp32p4
idf.py build
cd .. && ./flash.sh --no-wifi --no-backup
```

`./flash.sh` reads the chip from the build's own `flasher_args.json`, so the
command is the same for every board. On the C6 and the P4 it will **not**
download a release: the published binary is Xtensa (S3) and those are RISC-V,
so you build locally or you get nothing.

Switching boards often? Keep one build folder each instead of wiping `build/`
(`build.*/` is gitignored), and flash that folder directly — `./flash.sh` only
looks at `build/`:

```bash
idf.py -B build.esp32p4 -DIDF_TARGET=esp32p4 -DSDKCONFIG=build.esp32p4/sdkconfig build
idf.py -B build.esp32p4 -DSDKCONFIG=build.esp32p4/sdkconfig -p /dev/cu.usbmodem* flash
```

Never build two targets at the same time: they share `managed_components/`.

## Traps

Symptom on the left, cause in the middle, what to do on the right. The point of
this table is that none of these announce themselves.

| Symptom | Cause | Fix |
|---|---|---|
| `set-target` refuses: *doesn't seem to be a CMake build directory* | build dir belongs to the other target | `rm -rf build sdkconfig` first |
| Edited `sdkconfig.defaults*` and nothing changed | IDF does not reapply defaults over an existing sdkconfig | delete `firmware/sdkconfig` |
| cmake: `xtensa-esp32s3-elf-gcc` not in PATH | `export.sh` only exports toolchains for registered targets | `~/esp/esp-idf/install.sh esp32c6,esp32s3` |
| Build dies at *Build assets binary*, `No module named 'png'` | the LVGL asset converter imports pypng from IDF's own venv, and it is not an IDF requirement | `~/.espressif/python_env/idf5.5_py3.9_env/bin/python -m pip install pypng` |
| Asset build says `Invalid LVGL version format: 9.6.0~1` | a floating LVGL dependency selected a registry revision the asset converter cannot parse | keep LVGL pinned to `9.5.0` in `main/idf_component.yml`, for both targets |
| `install.sh` of IDF fails creating its venv | the venv is born from whatever `python3` is in PATH | run it with a clean PATH: `env PATH=/usr/bin:/bin bash ~/esp/esp-idf/install.sh esp32c6` |
| cmake/ninja missing | IDF's installer does not always bring them | `python $IDF_PATH/tools/idf_tools.py install cmake ninja` |
| Screen black, firmware clearly running | on the C6 the panel has no reset and no backlight pin: power is the AXP2101's **ALDO3** rail | cycle ALDO3 before `esp_lcd_panel_init()` — `bsp_c6_amoled_216` already does |
| Artwork never appears, `mmap_assets: The free size is less than storage partition required` | `esp_mmap_assets` maps the WHOLE partition and checks free MMU pages first; the C6 has less address space | keep the assets partition small (3MB works, 7MB does not) — the firmware survives by falling back to the vector mascot, which is why it is easy to miss |
| Rotation ignores `lv_display_set_rotation()` | LVGL needs DIRECT/FULL render mode and we run PARTIAL | rotate in the panel via MADCTL, and rotate touch with it |
| `swap_xy` returns `ESP_ERR_NOT_SUPPORTED` | you are on `esp_lcd_sh8601` | use `esp_lcd_co5300`; it implements mirror and swap_xy, and the S3 init table works byte for byte |
| Serial goes silent after a flash | after `hard_reset` the USB device **re-enumerates**: the old `/dev/cu.usbmodem*` node is gone (`OSError: Device not configured`) | wait ~3s, re-glob the path, reopen with retry |
| Serial silent and esptool cannot connect | do not toggle DTR/RTS to force a reset — on native USB-JTAG those lines drive reset and boot mode, and it leaves the port mute | unplug and replug the USB-C cable. **This board has no reset button** — but if a battery is fitted, the cable is NOT the reset either: unplugging USB only re-enumerates the USB device, the MCU keeps running on the cell. To actually restart it you need `esptool ... --after hard_reset`, or the firmware's own reboot |
| esptool still refuses | board not in download mode | unplug, hold **BOOT**, plug in, release |
| A button does nothing | on the C6 the KEY is **GPIO10**, not GPIO18 — every source including Waveshare's example config says 18, and there is no button there. The middle button is the PWR: not a GPIO at all, it arrives as an interrupt bit in the AXP2101 | find pins by measuring: every free pin as input with pull-up, log which one drops. Careful — "the button does nothing" is also what a brightness request at the limit produces |
| Board associates to WiFi then drops, stuck at "connecting" | could be the password, a missing SSID, a 5GHz-only network, or a post-association failure — all identical on screen | read the disconnect `reason` in the log: 15/204 password, 201 no AP, 205 connection fail |
| S3 logs SPI allocation failures or `wifi:mem fail` while internal free memory still looks positive | PSRAM forces static WiFi TX buffers, ignoring the shared dynamic count; IDF defaults to 16 buffers, and not all internal free memory supports DMA | set the S3 static TX count explicitly to 8; monitor DMA free/largest blocks, keep the small draw buffer and PSRAM allocation policy in the S3 defaults |
| P4 build: `Bootloader binary size 0x60c0 bytes is too large for partition table offset 0x8000` | the P4's bootloader starts at 0x2000, not 0x0, which leaves 0x6000 before the table | bootloader log level WARN (in `sdkconfig.defaults.esp32p4`). Do not move the table instead: NVS must stay at 0x9000, where `provision_wifi.py` writes |
| P4 associates to the AP, then `assert failed: sdio_rx_get_buffer ... (*buf)` and reboots, in a loop | esp_hosted allocates its SDIO receive buffer in **internal DMA** RAM on demand, and LVGL's objects had taken it: with `LV_USE_CLIB_MALLOC`, malloc sends anything under 16KB to internal. 42KB were left after the UI came up | the P4 defaults: `SPIRAM_MALLOC_ALWAYSINTERNAL=128`, lwIP to PSRAM, LVGL out of IRAM — 165KB free after that. Same disease as the S3 row above, other board |
| P4 screen black, firmware clearly running | its BSP's `bsp_display_brightness_init()` sets the LEDC backlight duty to **0**; the AMOLED BSPs' version turns the panel on at 100% | `main.c` calls `bsp_display_brightness_set(100)` right after init |
| P4 WiFi fails on the wire after bumping `esp_hosted` / `esp_wifi_remote` | the onboard C6 runs a fixed slave image, and Waveshare validated the host line against it: for IDF < 6.0, `esp_hosted 1.4.*` and `esp_wifi_remote 0.14.*` | keep those pins in `main/idf_component.yml` unless the C6 is reflashed to match |
| P4 picture upside down, or you want it standing | no IMU on that board, and the adapter cannot rotate after boot | `provision_wifi.py --rotation 270` (90/270 lie it down, 0/180 stand it up). Touch follows on its own: `main.c` derives its flags from the rotation |
| Editing `main/idf_component.yml` bumped versions in the S3's `dependencies.lock` | a new manifest hash makes the manager re-solve every dependency within range | restore the old entries and keep only the new `manifest_hash`; the S3 is the hardware-verified build and CI publishes from that lock |
| A board's components vanished from `managed_components/` | building a target syncs the folder to that target's lock and deletes the rest | expected — the next build of the other target downloads them again. The C6 and the P4 have their own `dependencies.lock.<target>` |
| `ninja: error: '.../managed_components/<component>/<file>.c' ... missing and no known rule to make it` | the row above, in a per-target build folder: another target's build swapped `managed_components/`, and an incremental build of this folder never reruns the component manager | `idf.py -B build.<target> -DSDKCONFIG=build.<target>/sdkconfig reconfigure`, then build. Every time you switch targets |
| `provision_wifi.py` says *no terminal to ask on* | Claude Code's `!` has no TTY, and the script reads the password from one on purpose | run it in a real terminal window |
| P4: screen frozen on its last frame, board stops polling (`board_age_s` climbing), no crash, serial silent | the PPA's scale-rotate-mirror unit HANGS rotating the adapter's partial areas: the LVGL task blocks in the flush, then the network task blocks on the LVGL lock. Showed up the moment the screen got busier (a progress bar redrawing every second) | already fixed by `firmware/components/esp_driver_ppa`, a local override that does that one rotation on the CPU — read its README. Espressif's `bypass_mb_order` patch alone is NOT enough: it stops the hang, but the rotated areas never reach the frame buffer (LVGL renders, touch works, the panel never changes) |
| Added a component under `firmware/components/` and the build still uses the old one | the component list is fixed when CMake configures; an incremental build does not look again | `idf.py reconfigure`, then check `build*/project_description.json` → `build_component_info.<name>.dir` |
| P4 reboots every time you read its serial | its USB is a CH343 bridge, and macOS toggles RTS when the port opens and closes — RTS drives EN. `--no-reset` cannot prevent it | expect a reboot at the start and at the end of every capture; read the boot, not a live session |
| Changed the bridge and nothing changed | the bridge runs from INSIDE the app bundle (`Wisp.app/Contents/Resources/bridge`), not from the repo | `./mac/build.sh`, replace `~/Applications/Wisp.app`, relaunch. Wait for the old bridge process to exit first: a new app that finds one still answering adopts it, and is left with no bridge when it dies |
| Edited `bridge/hook.sh` and the hooks still run the old one | Claude Code runs the COPY at `~/.wisp/hook.sh` (and `~/.wisp/approve.sh`) | `bridge/install_hook.py` — it now refreshes both copies even when `settings.json` needs no change |
| An accented title shows an empty box on the board | the board's Montserrat faces are ASCII-only | text that only the board shows goes through `_board_text()` in `server.py`, which folds accents (Diário → Diario); the Mac app keeps them |
| Calendar card says "no meetings" but there is one | the card reads the Mac's Calendar (via the app, EventKit) and Google (secret iCal addresses in `google_calendars`). A Google-only agenda is invisible to the first | put the calendar's **secret** iCal address in `~/.wisp/config.json` — the PUBLIC address 404s unless the calendar is public. The card says "calendar off", "calendar locked" or "google calendar error" when it cannot see, instead of claiming a free day |
| Limits on screen are days old | the source is Claude Code's own cache in `~/.claude.json` (`cachedUsageUtilization`), which can sit unrefreshed | tick **"Fetch real limits"** in the Wisp.app panel: the app then fetches from Anthropic with keychain access and publishes to the bridge, taking precedence over the cache |
| Wisp asks for the `login` keychain password over and over — ten times a day — even with a stable signing identity | macOS checks two lists, and only one of them survives. The item's ACL keeps the app (the designated requirement is stable since `create-identity.sh`); the **partition list** does not. Claude Code saves the credential with `security add-generic-password -U`, and an update through that tool rewrites the partition list as `apple-tool:`, dropping the entry your password just added — once per token refresh, and once per OAuth grant of every MCP server, since they share this item. The tell: the ACL had five Wisp entries, one per build, and the partition list exactly one | read it through `/usr/bin/security`, the one caller both lists already trust, and keep the token until its own `expiresAt` — `mac/Sources/Limits.swift` does both. The direct `SecItemCopyMatching` stays as the fallback |
| Music card empty or stuck after a macOS update | Apple tightened MediaRemote again: perl's `com.apple.perl` identity no longer trusted (the adapter runs and sees nothing, it never errors), or library validation on `/usr/bin/perl` (the adapter cannot load and keeps dying) | the bridge falls back to Spotify via AppleScript by itself, so only Spotify works until the adapter is fixed. `curl -s localhost:4666/debug` → `music` says which source is on and why (`running, sees nothing`, `adapter exited 3x within 60s`) |

## Not bugs — do not "fix" these

- **The mascot does not animate when image art is loaded.** Deliberate, and
  measured: keeping the frame loop running reinvalidated the whole alpha image
  every frame — 6 FPS and 1.6KB of internal RAM at the minimum. An image is
  already the whole character; it only needs to change when the state changes.
  The vector mascot (the fallback when assets fail to mount) *is* animated, so
  "it used to animate" usually means the assets partition stopped mounting.
- **`ui: FPS: 0` or `1` with image art.** That is a quiet screen, not a slow
  one. The counter only counts real refreshes.
- **`esp_mmap_assets`'s `checksum` config field is 0 on purpose.** When the
  binary starts with the `MMAP` magic the component uses the checksum from the
  header and ignores the config. A constant there validates nothing and goes
  stale the moment the art changes — it reads like verification and isn't.
- **`QMI8658: Failed to read WHO_AM_I` at boot.** The IMU address depends on how
  SA0 is strapped, and the code tries both. The first failure is the probe.
  On the P4 both fail: it has no IMU.
- **`realce de saturacao: 1.40x` on the P4.** Deliberate: the IPS LCD washes out
  the colours the AMOLED shows vivid, so the P4 boosts saturation in a lookup
  table on every flushed area (`BOARD_COR_SATURACAO`). The interface colours in
  `ui.c` stay the same on every board. Corollary: anything meant to read as
  neutral must be a true grey — the table boosts every chroma, and a dark purple
  bar track turned into a loud blue band there.
- **The approve hook makes Claude Code wait.** `approve.sh` holds a permission
  prompt up to `approve_wait_s` (30s) for a tap on the board — but only while a
  single-screen board is polling; with none, it answers "no decision" at once.
  Whether the terminal dialog shows during that wait is undocumented and not yet
  verified on this setup.

## Where things are

| Path | What |
|---|---|
| `firmware/main/board.h` | the only place that knows which board this is |
| `firmware/components/bsp_c6_amoled_216/` | the nine BSP symbols, reimplemented for the C6 (the S3 and the P4 use Waveshare's official BSPs) |
| `firmware/main/ui.c` | everything visual, common to every board; the layout follows the canvas size |
| `firmware/sdkconfig.defaults` + `.esp32s3` / `.esp32c6` / `.esp32p4` | shared config plus per-chip; the split is required because `CONFIG_SPIRAM` and `ESP32S3_*_CACHE` do not exist in the C6's Kconfig |
| `firmware/dependencies.lock` / `.esp32c6` / `.esp32p4` | one component lock per target (`firmware/CMakeLists.txt`); the S3 keeps the plain name because CI builds it |
| `firmware/components/esp_driver_ppa/` | IDF 5.5.5's PPA driver with the P4's rotation done on the CPU — why, in its README |
| `bridge/nowplaying.py` (+ `spotify.py`), `macros.py`, `gcal.py` | the single-screen board's extras: music and its controls from macOS's Now Playing, through the vendored `mac/vendor/mediaremote-adapter` (a perl script and a small framework that `mac/build.sh` compiles), with Spotify via AppleScript as the fallback; the action buttons (Terminal via Orca's CLI, Lock, caffeinate, your own commands); Google Calendar (secret iCal, recurrences expanded) |
| `bridge/approve.sh` | the synchronous PermissionRequest hook behind the board's Approve/Deny |
| `mac/Sources/Calendar.swift` | the app reads the Mac's Calendar (EventKit) and publishes the next meeting to the bridge |
| `firmware/README.md` | the hardware detail behind all of the above |

## Verification expectations

State what you actually checked. Compiling for a target is not the same as
running on it, and the difference matters here: at the time of writing, the C6
path is verified on hardware, and since 2026-08-25 **the S3 path is verified on
hardware too**: the bench S3 (identified by PSRAM being present at all)
ran an `idf.py app-flash` of a `main.c` change and was confirmed talking to the
bridge again. Note the S3 carries a battery, so see the reset row above before
assuming a power-cycle happened.

Since 2026-11-30 **the P4 path is verified on hardware** (chip revision v3.2):
display, the single-screen layout with live data (photographed on the board,
iterated with the user), WiFi through the C6, mDNS discovery and continuous
polling (`board_age_s: 0`), ~150KB of internal RAM stable, and **touch** — the
Spotify play button started the music, which also proves the rotation-derived
touch flags. The calendar card was confirmed through the bridge's payload
("tomorrow 10:00"), not yet photographed. Since 2026-12-01 the music comes from
macOS Now Playing, and the user confirmed YouTube on the board. NOT verified:
Approve/Deny (no permission prompt has come up with the board polling), the
music buttons through Now Playing, the layout revised after the design critique
(flashed, not yet photographed), and the Orca tab switch and the caffeinate
toggle after their last change. Its USB goes through a CH343
bridge chip, not native USB: RTS resets it cleanly, and the DTR/RTS warning
above does not apply to it.
