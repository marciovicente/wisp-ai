"""Read Codex subscription limits through its supported local App Server RPC.

No transcript scraping or credential parsing. Codex owns authentication; Wisp
only retains quota windows. The collector never starts a thread or model turn.
"""
from __future__ import annotations

import json
import math
import os
import queue
import shutil
import subprocess
import threading
import time
from pathlib import Path

REFRESH_S = 300
MAX_BACKOFF_S = 3600
CACHE = Path.home() / ".wisp" / "codex-limits.json"


def find_binary() -> str | None:
    found = shutil.which("codex")
    if found:
        return found
    # Finder does not inherit the user's interactive shell PATH.
    for path in [Path.home() / ".local/bin/codex",
                 Path("/opt/homebrew/bin/codex"), Path("/usr/local/bin/codex"),
                 Path("/Applications/Codex.app/Contents/Resources/codex")]:
        if path.is_file() and os.access(path, os.X_OK):
            return str(path)
    return None


def number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def quota_data(result: dict) -> dict:
    """Keep only documented quota fields, including separate metered buckets."""
    if not isinstance(result, dict):
        raise ValueError("Codex returned invalid limits")
    buckets = result.get("rateLimitsByLimitId")
    if not isinstance(buckets, dict) or not buckets:
        buckets = {"codex": result.get("rateLimits")}
    clean = {}
    for key, bucket in buckets.items():
        if not isinstance(bucket, dict):
            continue
        windows = {}
        for kind in ("primary", "secondary"):
            window = bucket.get(kind)
            if not isinstance(window, dict):
                continue
            pct, duration, reset = (window.get(k) for k in
                                    ("usedPercent", "windowDurationMins", "resetsAt"))
            if not number(pct) or not 0 <= pct <= 100:
                continue
            # An absent duration/reset is unknown, not an invented 5h window.
            windows[kind] = {"usedPercent": pct,
                             "windowDurationMins": duration if number(duration) and duration > 0 else None,
                             "resetsAt": reset if number(reset) and reset > 0 else None}
        if windows:
            name = bucket.get("limitName")
            windows["limitName"] = name[:60] if isinstance(name, str) else str(key)[:60]
            clean[str(key)] = windows
    if not clean:
        raise ValueError("Codex returned no subscription limits; check its login and plan")
    return {"rateLimitsByLimitId": clean}


def fetch(binary: str, stop: threading.Event | None = None, timeout: float = 20) -> dict:
    """One bounded read, with the child always reaped (also on shutdown)."""
    proc = subprocess.Popen([binary, "app-server", "--listen", "stdio://"],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)
    inbox = queue.Queue()

    def read():
        try:
            for line in proc.stdout:
                try:
                    inbox.put(json.loads(line))
                except ValueError:
                    pass
        finally:
            inbox.put(None)

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    deadline = time.monotonic() + timeout

    def send(message):
        proc.stdin.write(json.dumps(message) + "\n")
        proc.stdin.flush()

    def receive(request_id):
        while time.monotonic() < deadline:
            if stop and stop.is_set():
                raise RuntimeError("Codex limits collector stopped")
            try:
                message = inbox.get(timeout=min(.2, max(.01, deadline - time.monotonic())))
            except queue.Empty:
                continue
            if message is None:
                raise RuntimeError("Codex App Server closed before returning limits")
            if not isinstance(message, dict) or message.get("id") != request_id:
                continue
            if "error" in message:
                raise RuntimeError("Codex could not read subscription limits; check its login")
            return message.get("result")
        raise TimeoutError("Codex limits request timed out")

    try:
        send({"method": "initialize", "id": 1, "params": {"clientInfo": {
            "name": "wisp", "title": "Wisp", "version": "0.1.0"}}})
        receive(1)
        send({"method": "initialized"})
        send({"method": "account/rateLimits/read", "id": 2})
        return quota_data(receive(2))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        reader.join(timeout=1)
        proc.stdin.close()
        proc.stdout.close()


def normalize(payload: dict, fetched_at: float, now: float) -> dict:
    bars = []
    buckets = payload.get("rateLimitsByLimitId", {})
    for key, bucket in buckets.items():
        for kind in ("primary", "secondary"):
            window = bucket.get(kind)
            if not window:
                continue
            duration, reset = window["windowDurationMins"], window["resetsAt"]
            if duration is None:
                label = kind.capitalize()
            elif duration % 1440 == 0:
                label = f"{duration / 1440:g}d"
            elif duration % 60 == 0:
                label = f"{duration / 60:g}h"
            else:
                label = f"{duration:g}min"
            if len(buckets) > 1:
                label = f"{bucket['limitName']} {label}"
            remaining = reset - now if reset else None
            expired = remaining is not None and remaining <= 0
            if remaining is None:
                resets_in = "—"
            elif expired:
                resets_in = "now"
            elif remaining < 3600:
                resets_in = f"{max(1, math.ceil(remaining / 60))}min"
            elif remaining < 86400:
                resets_in = f"{math.ceil(remaining / 3600)}h"
            else:
                resets_in = f"{math.ceil(remaining / 86400)}d"
            elapsed = None
            if not expired and duration and reset:
                measured_remaining = reset - fetched_at
                if 0 < measured_remaining <= duration * 60:
                    elapsed = round(100 * (1 - measured_remaining / (duration * 60)))
            pct = round(window["usedPercent"])
            bars.append({"kind": f"{key}:{kind}", "label": label, "pct": pct,
                         "window_mins": duration,
                         "resets_in": resets_in, "expired": expired,
                         "elapsed_pct": elapsed, "active": not expired,
                         "severity": "critical" if pct >= 90 else "warning" if pct >= 75 else "normal"})
    return {"ok": bool(bars), "bars": bars, "age_s": int(max(0, now - fetched_at)),
            "source": "live", "peak": max((b["pct"] for b in bars if not b["expired"]), default=-1)}


class Collector:
    def __init__(self, cache: Path = CACHE):
        self.cache = cache
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.thread = None
        self.payload = {}
        self.fetched_at = 0.0
        self.next_attempt = 0.0
        self.backoff = REFRESH_S
        self.error = ""
        try:
            saved = json.loads(cache.read_text())
            self.payload = quota_data(saved.get("payload", {})) if saved.get("payload") else {}
            for attr in ("fetched_at", "next_attempt", "backoff"):
                value = saved.get(attr)
                if number(value) and value >= 0:
                    setattr(self, attr, value)
            self.backoff = min(MAX_BACKOFF_S, max(REFRESH_S, self.backoff))
            self.next_attempt = min(self.next_attempt, time.time() + MAX_BACKOFF_S)
            self.error = str(saved.get("error") or "")[:200]
        except (OSError, ValueError, TypeError, AttributeError):
            pass

    def snapshot(self) -> dict:
        with self.lock:
            result = normalize(self.payload, self.fetched_at, time.time()) if self.payload else {
                "ok": False, "bars": [], "age_s": -1, "peak": -1, "source": ""}
            result["error"] = self.error
            return result

    def refresh(self) -> None:
        try:
            binary = find_binary()
            if not binary:
                raise RuntimeError("Codex executable not found; install Codex CLI")
            payload = fetch(binary, self.stop_event)
            now = time.time()
            with self.lock:
                self.payload, self.fetched_at, self.error = payload, now, ""
                self.backoff = REFRESH_S
                self.next_attempt = now + REFRESH_S
        except (OSError, ValueError, RuntimeError) as exc:
            if self.stop_event.is_set():
                return
            with self.lock:
                self.error = str(exc)[:200]
                self.next_attempt = time.time() + self.backoff
                self.backoff = min(MAX_BACKOFF_S, self.backoff * 2)
        with self.lock:
            saved = {k: getattr(self, k) for k in
                     ("payload", "fetched_at", "next_attempt", "backoff", "error")}
        try:
            self.cache.parent.mkdir(parents=True, exist_ok=True)
            tmp = self.cache.with_suffix(".tmp")
            tmp.write_text(json.dumps(saved))
            tmp.replace(self.cache)
        except OSError:
            pass

    def start(self):
        def run():
            while not self.stop_event.is_set():
                delay = max(0, self.next_attempt - time.time())
                if self.stop_event.wait(delay):
                    break
                self.refresh()
        self.thread = threading.Thread(target=run, daemon=True)
        self.thread.start()

    def stop(self):
        self.stop_event.set()
        if self.thread:
            self.thread.join(timeout=3)
