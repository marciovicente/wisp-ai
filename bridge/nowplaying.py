"""
Music on the board: whatever macOS shows as Now Playing (Spotify, YouTube in a
browser, Apple Music, ...), with play/pause, next and previous.

Read through MediaRemote, the private framework behind Control Center's Now
Playing. Since macOS 15.4 it answers only callers signed com.apple.*: anything
else gets nil, not an error. /usr/bin/perl is com.apple.perl, so the vendored
mediaremote-adapter (mac/vendor/) loads its small framework into perl, and its
`stream` prints the state as one JSON line per change — no polling, idle at 0%
CPU. Wisp.app carries both in Contents/Resources, next to the bridge.

Spotify through AppleScript (spotify.py, what this was before) is the fallback,
and it covers the three ways this breaks:
  - the adapter is not there (server.py run from the repo);
  - it keeps dying (Apple turns on library validation for perl, or removes
    perl): DEATHS exits within WINDOW_S and it is not restarted again;
  - it runs and sees nothing (Apple stops trusting perl's identity: no error,
    just nil, forever). So whenever Now Playing is empty, AppleScript is asked.
/debug says which one is on the board, and why.

Stdlib only.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import subprocess
import threading
import time

import spotify

# Wisp.app/Contents/Resources/ — the bridge runs from its bridge/ folder.
RES = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(RES, "mediaremote-adapter.pl")
FRAMEWORK = os.path.join(RES, "MediaRemoteAdapter.framework")

# MediaRemote's command ids (MRCommand), as the adapter's `send` takes them.
COMMANDS = {"playpause": "2", "next": "4", "prev": "5"}
# This many exits within the window: broken, not a hiccup.
DEATHS, WINDOW_S = 3, 60.0


def parse(payload: dict, now: float) -> dict | None:
    """One `stream --micros` payload -> the fields we use. None = nothing
    playing (the adapter then sends {})."""
    if not payload.get("title"):
        return None

    def secs(key: str) -> float:
        v = payload.get(key)
        return v / 1e6 if isinstance(v, (int, float)) else 0.0

    rate = payload.get("playbackRate")      # Spotify sends none
    return {
        "playing": payload.get("playing") is True,
        "title": str(payload["title"]), "artist": str(payload.get("artist") or ""),
        "dur": secs("durationMicros"), "pos": secs("elapsedTimeMicros"),
        # The elapsed time is the one AT this timestamp; lacking one, at reading.
        "ts": secs("timestampEpochMicros") or now,
        "rate": rate if isinstance(rate, (int, float)) and rate > 0 else 1.0,
        "id": str(payload.get("contentItemIdentifier") or "|".join(
            str(payload.get(k) or "") for k in ("bundleIdentifier", "title", "artist", "album"))),
        "app": str(payload.get("bundleIdentifier") or ""),
        "art": payload.get("artworkData") or "",
    }


def position(n: dict, now: float) -> int:
    """Seconds into the track NOW. MediaRemote reports only on events (play,
    pause, seek, track), so while playing the position is projected from its
    timestamp: the progress bar moves on every board poll."""
    pos = n["pos"] + (max(0.0, now - n["ts"]) * n["rate"] if n["playing"] else 0.0)
    if n["dur"]:
        pos = min(pos, n["dur"])
    return int(max(pos, 0.0))


def art_id(item: str) -> str:
    """Short and stable per item: the board keeps 11 characters (sp_art[12])
    and fetches /art?id= only when the id changes."""
    return hashlib.sha1(item.encode()).hexdigest()[:8]


def gave_up(deaths: list, now: float) -> bool:
    """DEATHS exits within WINDOW_S: stop restarting the adapter."""
    return sum(1 for t in deaths if now - t <= WINDOW_S) >= DEATHS


class NowPlaying:
    """Same interface as spotify.Spotify, which server.py used before."""

    def __init__(self, script: str = SCRIPT, framework: str = FRAMEWORK):
        self.cmd = ["/usr/bin/perl", script, framework]
        ok = os.path.isfile(script) and os.path.isfile(os.path.join(framework, "MediaRemoteAdapter"))
        self.why = "" if ok else "adapter missing"     # set = the adapter is off for good
        self.lock = threading.Lock()
        self.now: dict | None = None
        self.art_item = ""          # the item self.art belongs to
        self.art: bytes | None = None
        self.proc: subprocess.Popen | None = None
        self.deaths: list = []
        self.stopping = False
        # The fallback runs osascript only while Now Playing has nothing.
        self.spotify = spotify.Spotify(wanted=lambda: self._current() is None)

    def _current(self) -> dict | None:
        with self.lock:
            return self.now

    def start(self) -> None:
        self.spotify.start()
        if not self.why:
            threading.Thread(target=self._loop, daemon=True).start()

    def stop(self) -> None:
        """Takes perl down with the bridge (server.py's _shutdown).
        ponytail: a SIGKILLed bridge leaves it behind until its next line,
        where the closed pipe ends it."""
        self.stopping = True
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()

    def _loop(self) -> None:
        backoff = 1.0
        while not self.stopping:
            began = time.time()
            try:
                self.proc = subprocess.Popen(
                    self.cmd + ["stream", "--no-diff", "--micros"],
                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                    encoding="utf-8", errors="replace")
                for line in self.proc.stdout:
                    self._feed(line)
                self.proc.wait()
            except Exception:   # never take the bridge down over music
                pass
            with self.lock:
                self.now = None     # stale once it died: AppleScript answers meanwhile
            t = time.time()
            self.deaths.append(t)
            if gave_up(self.deaths, t):
                # ponytail: off until the bridge restarts; retry every few
                # minutes if a burst of crashes ever turns out to be transient.
                self.why = f"adapter exited {DEATHS}x within {int(WINDOW_S)}s"
                return
            backoff = 1.0 if t - began > WINDOW_S else min(backoff * 2, 30.0)
            time.sleep(backoff)

    def _feed(self, line: str) -> None:
        try:
            n = parse(json.loads(line).get("payload") or {}, time.time())
        except (ValueError, AttributeError):
            return      # a line we cannot read is skipped, the stream goes on
        if n and n["art"] and n["id"] != self.art_item:
            # Once per item, outside the lock. The picture often comes a
            # payload or two after the title: until then the item has no art.
            try:
                art = spotify.cover_from_bytes(base64.b64decode(n["art"]))
            except ValueError:
                art = None
            with self.lock:
                self.art_item, self.art = n["id"], art
        if n:
            del n["art"]    # ~150KB of base64, already used
        with self.lock:
            self.now = n

    def snapshot(self) -> dict | None:
        """What the board shows: Now Playing when it has something, else
        Spotify through AppleScript. The same keys either way."""
        with self.lock:
            n = self.now
            has_art = bool(n) and self.art is not None and self.art_item == n["id"]
        if not n:
            return self.spotify.snapshot()
        return {"t": n["title"][:47], "a": n["artist"][:39], "p": 1 if n["playing"] else 0,
                "pos": position(n, time.time()), "dur": int(n["dur"]),
                "art": art_id(n["id"]) if has_art else ""}

    def cover(self, aid: str) -> bytes | None:
        with self.lock:
            if aid and self.art is not None and aid == art_id(self.art_item):
                return self.art
        return self.spotify.cover(aid)

    def control(self, cmd: str) -> bool:
        """To whoever is on the board: Now Playing's app, else Spotify. The
        stream reports the result by itself."""
        if cmd not in COMMANDS:
            return False
        if self._current() is None:
            return self.spotify.control(cmd)
        try:
            subprocess.run(self.cmd + ["send", COMMANDS[cmd]], capture_output=True, timeout=5)
        except (OSError, subprocess.SubprocessError):
            return False
        return True

    def status(self) -> dict:
        """For /debug: which source is on the board, and why."""
        n = self._current()
        if self.proc is not None and self.proc.poll() is None:
            adapter = "running" if n else "running, sees nothing"
        else:
            adapter = self.why or "starting"
        return {"source": f"now playing ({n['app']})" if n else "spotify via applescript",
                "adapter": adapter, "adapter_exits": len(self.deaths)}
