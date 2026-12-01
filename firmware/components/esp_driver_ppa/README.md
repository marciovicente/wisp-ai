# esp_driver_ppa — local override of IDF 5.5.5's

A copy of `$IDF_PATH/components/esp_driver_ppa` from ESP-IDF **v5.5.5**, with
one addition in `src/ppa_srm.c`, marked `WISP:`. A component in the project's
`components/` replaces the IDF one of the same name, so the fix travels with
the repository instead of being a patch on everyone's global IDF install.

Adding (or removing) this folder needs `idf.py reconfigure`: a plain
incremental build keeps using whichever copy CMake found the last time it
configured. Check with `build*/project_description.json`, key
`build_component_info.esp_driver_ppa.dir`.

## Why

On the P4 the screen is rotated in software: `esp_lvgl_adapter` copies every
rendered area into the frame buffer through the PPA's scale-rotate-mirror unit,
rotated 90°. Measured on the bench, with the single-screen layout:

- **Stock IDF 5.5.5:** the board froze for good on its first redraw after the
  first bridge reply — every boot, at the same point. The PPA hung inside a
  transfer, the LVGL task blocked in the flush, the network task blocked
  waiting for the LVGL lock: last frame on screen, no polling, no crash, no
  reboot, nothing more on the serial.
- **With Espressif's fix** (`bypass_mb_order` forced on, shipped as
  `0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch` with
  `espressif/esp_lvgl_adapter`, written for IDF 6.0): no more hang — LVGL kept
  rendering, touch worked — but the rotated areas never reached the frame
  buffer. The panel kept showing the frame from before.

So `ppa_do_scale_rotate_mirror()` now handles that exact operation — RGB565 in
and out, no scaling, no mirroring, no swaps, blocking — on the CPU, in 32x32
tiles, and writes the cache back for the DPI's DMA. Anything else still goes to
the hardware, unchanged. A whole-screen redraw is a few tens of milliseconds on
the 400MHz P4; the usual partial updates are a fraction of that.

## Keeping it

On the S3 and the C6 this component compiles nothing — its sources are gated by
`CONFIG_SOC_PPA_SUPPORTED`, exactly as upstream. When moving to a new ESP-IDF,
re-copy the component from that IDF and re-apply the `WISP:` block, or delete
this folder if that IDF's PPA no longer hangs on these transfers.
