"""
Buttons on the board that do things on the Mac.

Three are built in:
  Terminal — brings forward the terminal of the session that needs you. Inside
             Orca it switches to that exact tab (Orca's CLI, matched by the
             tab:pane that arrives with every hook — see hook.sh); anywhere
             else it brings the app forward, since an arbitrary terminal
             exposes no way to pick a tab.
  Lock     — sleeps the display, which locks the Mac when it asks for the
             password on wake (System Settings > Lock Screen).
  Awake    — toggles `caffeinate`: the Mac does not sleep while it is on.

The rest come from ~/.wisp/config.json, as shell commands:

    "macros": [{"label": "Tests", "cmd": "cd ~/git/app && make test"}]

The board only ever sends an INDEX. The command lives in your config, on your
disk; nothing that arrives over the network becomes a command line.

Stdlib only.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import threading
import time

MAX = 4              # buttons on the board
SHOW_RESULT_S = 600  # a finished run keeps its colour this long
RUN_TIMEOUT_S = 900

# "ic" names an icon the board draws instead of the label.
BUILTIN = [{"label": "Terminal", "do": "focus", "ic": "terminal"},
           {"label": "Lock", "do": "lock", "ic": "lock"},
           {"label": "Awake", "do": "awake", "ic": "awake"}]

ORCA = "com.stablyai.orca"
ORCA_CLI = "/Applications/Orca.app/Contents/Resources/bin/orca"

_BUNDLE = re.compile(r"^[A-Za-z0-9.-]{3,80}$")
_PANE = re.compile(r"^[A-Za-z0-9-]{8,64}:[A-Za-z0-9-]{8,64}$")


def is_bundle_id(s: str) -> bool:
    """What hook.sh sends is only used if it looks like a bundle id — it ends up
    as an argument to `open -b`."""
    return bool(_BUNDLE.match(s or ""))


def is_pane(s: str) -> bool:
    return bool(_PANE.match(s or ""))


def orca_handle(listing: dict, pane: str) -> str | None:
    """The terminal handle Orca's CLI wants, from `orca terminal list --json`
    and the session's tab:pane. Falls back to any terminal in that tab."""
    tab, leaf = pane.split(":", 1)
    terminals = (listing.get("result") or listing).get("terminals") or []
    same_tab = [t for t in terminals if t.get("tabId") == tab]
    exact = [t for t in same_tab if t.get("leafId") == leaf]
    best = (exact or same_tab or [None])[0]
    return best.get("handle") if best else None


class Macros:
    def __init__(self, configured: list | None = None):
        mine = [{"label": str(m["label"])[:15], "cmd": str(m["cmd"])}
                for m in (configured or [])
                if isinstance(m, dict) and m.get("label") and m.get("cmd")]
        self.items = (BUILTIN + mine)[:MAX]
        self.lock = threading.Lock()
        self.status: dict = {}     # index -> ("run" | "ok" | "fail", when)
        self.awake: subprocess.Popen | None = None

    def run(self, i: int, focus_app: str = "", focus_pane: str = "") -> bool:
        if not 0 <= i < len(self.items):
            return False
        item = self.items[i]
        if item.get("do") == "lock":
            subprocess.Popen(["/usr/bin/pmset", "displaysleepnow"])
        elif item.get("do") == "focus":
            if not is_bundle_id(focus_app):
                return False
            threading.Thread(target=self._focus, args=(focus_app, focus_pane), daemon=True).start()
        elif item.get("do") == "awake":
            self._toggle_awake()
        else:
            with self.lock:
                if self.status.get(i, ("",))[0] == "run":
                    return False          # one run at a time per button
                self.status[i] = ("run", time.time())
            threading.Thread(target=self._shell, args=(i, item["cmd"]), daemon=True).start()
        return True

    def _focus(self, app: str, pane: str) -> None:
        # Orca first switches the tab, then the app comes forward showing it.
        if app == ORCA and is_pane(pane) and os.path.exists(ORCA_CLI):
            try:
                r = subprocess.run([ORCA_CLI, "terminal", "list", "--json"],
                                   capture_output=True, text=True, timeout=15)
                handle = orca_handle(json.loads(r.stdout), pane) if r.returncode == 0 else None
                if handle:
                    subprocess.run([ORCA_CLI, "terminal", "switch", "--terminal", handle],
                                   capture_output=True, timeout=15)
            except (OSError, subprocess.SubprocessError, ValueError, KeyError):
                pass    # still bring the app forward below
        subprocess.run(["/usr/bin/open", "-b", app], capture_output=True, timeout=10)

    def _toggle_awake(self) -> None:
        """caffeinate -w <our pid> ends on its own when the bridge does: a
        bridge that dies or restarts never leaves the Mac awake forever."""
        with self.lock:
            if self.awake and self.awake.poll() is None:
                self.awake.terminate()
                self.awake = None
            else:
                self.awake = subprocess.Popen(["/usr/bin/caffeinate", "-di", "-w", str(os.getpid())])

    def _shell(self, i: int, cmd: str) -> None:
        try:
            r = subprocess.run(cmd, shell=True, cwd=os.path.expanduser("~"),
                               capture_output=True, timeout=RUN_TIMEOUT_S)
            verdict = "ok" if r.returncode == 0 else "fail"
        except (OSError, subprocess.SubprocessError):
            verdict = "fail"
        with self.lock:
            self.status[i] = (verdict, time.time())

    def snapshot(self) -> list:
        now = time.time()
        with self.lock:
            awake = bool(self.awake and self.awake.poll() is None)
            out = []
            for i, item in enumerate(self.items):
                if item.get("do") == "awake":
                    s = "on" if awake else ""
                else:
                    s, at = self.status.get(i, ("", 0.0))
                    if s != "run" and now - at > SHOW_RESULT_S:
                        s = ""
                entry = {"l": item["label"], "s": s}
                if item.get("ic"):
                    entry["ic"] = item["ic"]
                out.append(entry)
            return out
