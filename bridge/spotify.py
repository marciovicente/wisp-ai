"""
Spotify on the board: what is playing, and play/pause/next/previous.

Read through AppleScript, which Spotify supports officially and which needs no
API key and no login. The price is one macOS consent: the first query asks
"Wisp wants to control Spotify" — the bridge runs under Wisp.app, so the prompt
and the permission belong to the app.

Polled only while Spotify is running. `pgrep` costs nothing; spawning osascript
every few seconds for an app that is not even open would be noise.

The album art goes to the board as raw RGB565, ART x ART pixels: the Mac
resizes it once per track with `sips` (ships with macOS), and the board only
copies bytes into an image — no JPEG decoding on the microcontroller.

Stdlib only.
"""
from __future__ import annotations

import hashlib
import os
import struct
import subprocess
import tempfile
import threading
import time

POLL_S = 3.0
# Pixels per side on the board, 128*128*2 = 32KB per cover. The firmware's
# WISP_COVER_SIZE (firmware/main/ui.h) must say the same.
ART = 128

# `is running` does not launch Spotify; `tell` would.
_READ = '''
if application "Spotify" is running then
  tell application "Spotify"
    if player state is stopped then return "stopped"
    set t to current track
    return (player state as string) & tab & (name of t) & tab & (artist of t) & tab & ((duration of t) as string) & tab & ((player position) as string) & tab & (artwork url of t) & tab & (id of t)
  end tell
end if
return ""
'''

COMMANDS = {"playpause": "playpause", "next": "next track", "prev": "previous track"}


def parse(out: str) -> dict | None:
    """osascript's line -> the fields we use. None = nothing playing."""
    parts = out.strip().split("\t")
    if len(parts) < 7:
        return None
    state, title, artist, dur, pos, art_url, track_id = parts[:7]

    def num(s: str) -> float:
        # `as string` follows the Mac's locale: "63,5" on a Brazilian system.
        try:
            return float(s.replace(",", "."))
        except ValueError:
            return 0.0

    return {"state": state, "title": title, "artist": artist,
            "dur": int(num(dur) / 1000), "pos": num(pos),
            "art_url": art_url, "id": track_id}


def bmp_to_rgb565(data: bytes) -> bytes:
    """An uncompressed 24/32-bit BMP (what `sips -s format bmp` writes) ->
    little-endian RGB565, top row first, which is LVGL's native layout."""
    if data[:2] != b"BM":
        raise ValueError("not a BMP")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp not in (24, 32) or w <= 0 or h == 0:
        raise ValueError(f"unsupported BMP ({bpp} bpp, {w}x{h})")
    bottom_up, h = h > 0, abs(h)
    step = bpp // 8
    row = (w * step + 3) & ~3          # BMP rows are padded to 4 bytes
    out = bytearray(w * h * 2)
    o = 0
    for y in range(h):
        src = off + (h - 1 - y if bottom_up else y) * row
        for x in range(src, src + w * step, step):
            b, g, r = data[x], data[x + 1], data[x + 2]
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out[o] = v & 0xFF
            out[o + 1] = v >> 8
            o += 2
    return bytes(out)


def cover_from_bytes(data: bytes) -> bytes | None:
    """An image (JPEG, PNG: sips reads the content, not the name) -> ART x ART
    RGB565. None on any failure — no cover is a missing picture, never a
    reason to stop showing the track. nowplaying.py uses it too."""
    with tempfile.TemporaryDirectory(prefix="wisp-art-") as tmp:
        src, bmp = os.path.join(tmp, "a.img"), os.path.join(tmp, "a.bmp")
        try:
            with open(src, "wb") as fh:
                fh.write(data)
            subprocess.run(["/usr/bin/sips", "-s", "format", "bmp", "-z", str(ART), str(ART),
                            src, "--out", bmp], check=True, capture_output=True, timeout=10)
            with open(bmp, "rb") as fh:
                return bmp_to_rgb565(fh.read())
        except (OSError, ValueError, subprocess.SubprocessError):
            return None


def _cover(url: str) -> bytes | None:
    """Download, then cover_from_bytes. None on any failure."""
    if not url.startswith("https://"):
        return None
    try:
        # curl rather than urllib: it trusts the macOS keychain, while the
        # system Python's certificate store is whatever shipped with it.
        r = subprocess.run(["/usr/bin/curl", "-s", "-f", "-m", "8", url],
                           check=True, capture_output=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    return cover_from_bytes(r.stdout)


class Spotify:
    def __init__(self, wanted=None):
        # None = always poll. nowplaying.py passes "only while Now Playing has
        # nothing", so osascript stays idle while the adapter does the work.
        self.wanted = wanted
        self.lock = threading.Lock()
        self.now: dict | None = None
        self.at = 0.0
        self.art_id = ""
        self.art: bytes | None = None
        self._wake = threading.Event()

    def start(self) -> None:
        threading.Thread(target=self._loop, daemon=True).start()

    def _loop(self) -> None:
        while True:
            try:
                self._poll()
            except Exception:   # never take the bridge down over music
                pass
            self._wake.wait(POLL_S)
            self._wake.clear()

    def _poll(self) -> None:
        if (self.wanted and not self.wanted()) or \
                subprocess.run(["/usr/bin/pgrep", "-xq", "Spotify"]).returncode != 0:
            with self.lock:
                self.now = None
            return
        r = subprocess.run(["/usr/bin/osascript", "-e", _READ],
                           capture_output=True, text=True, timeout=5)
        now = parse(r.stdout) if r.returncode == 0 else None
        art_id = hashlib.sha1(now["id"].encode()).hexdigest()[:8] if now else ""
        if now and art_id != self.art_id:
            art = _cover(now["art_url"])     # once per track, outside the lock
            with self.lock:
                self.art_id, self.art = art_id, art
        with self.lock:
            self.now, self.at = now, time.time()

    def control(self, cmd: str) -> bool:
        if cmd not in COMMANDS:
            return False
        subprocess.run(["/usr/bin/osascript", "-e",
                        f'tell application "Spotify" to {COMMANDS[cmd]}'],
                       capture_output=True, timeout=5)
        self._wake.set()    # show the new state now, not in up to POLL_S
        return True

    def snapshot(self) -> dict | None:
        """What the board shows. The position is projected to NOW when playing,
        so the progress bar moves on every board poll, not every POLL_S."""
        with self.lock:
            n, at, art_id, has_art = self.now, self.at, self.art_id, self.art is not None
        if not n:
            return None
        playing = n["state"] == "playing"
        pos = n["pos"] + (time.time() - at if playing else 0)
        if n["dur"]:
            pos = min(pos, n["dur"])
        return {"t": n["title"][:47], "a": n["artist"][:39], "p": 1 if playing else 0,
                "pos": int(pos), "dur": n["dur"], "art": art_id if has_art else ""}

    def cover(self, art_id: str) -> bytes | None:
        with self.lock:
            return self.art if art_id and art_id == self.art_id else None
