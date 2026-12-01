"""
Bridge between Claude Code / Codex and the Wisp clients.

Takes hook events from Claude Code, derives a state, and serves that state to
the board over HTTP.

Stdlib only — nothing to install.

Endpoints
    POST /hook    <- Claude Code sends its events here
    GET  /state   <- the board fetches state here (lean payload; ?dash=1 adds
                     what only the single-screen board shows)
    GET  /art     <- the current album cover, raw RGB565, for that board
    POST /act     <- that board's buttons: approve/deny, music, macros
    POST /perm    <- approve.sh holds a permission prompt here (local only)
    POST /calendar<- the menu bar app's next meeting (local only)
    GET  /health  <- liveness
    GET  /debug   <- full state, for a human to inspect

Usage:
    python3 bridge/server.py [port]
"""


# Lazy annotations: lets the module run on the system Python 3.9
# (/usr/bin/python3), which never changes and does not depend on asdf. Without
# this, `str | None` is evaluated at definition time and blows up on 3.9.
from __future__ import annotations

import datetime
import json
import os
import secrets
import signal
import sys
import threading
import time
import unicodedata
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, str(__import__("pathlib").Path(__file__).parent))
import usage    # noqa: E402
import limits   # noqa: E402
import weather  # noqa: E402
import announce  # noqa: E402
import config   # noqa: E402
import rolling  # noqa: E402
import codex_limits  # noqa: E402
import providers  # noqa: E402
import nowplaying  # noqa: E402
import macros  # noqa: E402
import gcal  # noqa: E402

PORT = 4666

# How long the "done" state stays visible before decaying to idle.
DONE_LINGER_S = 8.0
# How often usage is recomputed (incremental scan).
USAGE_REFRESH_S = 60.0
# Idle for longer than this: the board swaps the mascot for clock + weather.
# A motionless character tells you nothing; the time and temperature do.
#
# 5 minutes, not 2: at 2 the clock cut into an ordinary working pause —
# reading a diff, writing a long prompt — and the board looked like it had
# given up on a session that was still alive. The swap has to mean "done for
# now", not "you took a while".
REST_S = 300

# Mascot states. The board only receives the string.
IDLE = "idle"            # still, breathing
WORKING = "working"      # processing
TOOL = "tool"            # running a tool
ASKING = "asking"        # asked a question, blocked waiting for your answer
WAITING = "waiting"      # waiting for permission to act
DONE = "done"            # just finished
ERROR = "error"          # failed

# Tools that mean "Claude stopped and the ball is in your court".
# AskUserQuestion: a question with options. ExitPlanMode: a plan to approve.
BLOCKING_TOOLS = {"AskUserQuestion", "ExitPlanMode", "request_user_input"}


def _question_label(tool: str, tool_input) -> str:
    """
    Extracts a short label for whatever is being asked.

    AskUserQuestion carries questions[].header, which already arrives at ~12
    chars max because it is designed to become a chip in the UI — a perfect fit
    for a 480px screen.
    """
    if tool == "ExitPlanMode":
        return "approve plan"
    qs = (tool_input if isinstance(tool_input, dict) else {}).get("questions") or []
    if not isinstance(qs, list) or not qs:
        return "question"
    first = qs[0] if isinstance(qs[0], dict) else {}
    label = str(first.get("header") or first.get("question") or first.get("title") or "question")
    if len(qs) > 1:
        label = f"{label} +{len(qs) - 1}"
    return label


def _notification_label(msg) -> str:
    """Shortens the Claude Code notification so it fits in a bubble.

    What arrives here is a whole sentence: "Claude needs your permission to use
    AskUserQuestion" is 51 characters. The floating bubble is 190pt wide and the
    board truncates at 40 — the sentence overflowed both.

    And the sentence does not need saying: the mascot ALREADY looks like it
    asked for permission, and the panel ALREADY says which project. The only new
    information is the last word, the tool name. Same reasoning as
    _question_label just above, which already solved this for the other path.
    """
    m = str(msg or "").strip()
    if not m:
        return "needs you"
    marker = "permission to use "
    i = m.lower().find(marker)
    if i >= 0:
        return m[i + len(marker):].strip(" .") or "permission"
    if "waiting for your input" in m.lower():
        return "waiting for input"
    # Unknown format: return it whole instead of cutting blind. The display
    # side wraps to two lines now, so a long sentence looks ugly — not
    # unreadable.
    return m


# How many sessions the board can show at once. Beyond that the mascots would
# be too small to say anything.
MAX_SESSIONS = 4
# A session only appears on screen while it is ACTIVE. Stop iterating for this
# long and it disappears — an open, forgotten session is not information, it is
# clutter.
SESSION_ACTIVE_S = 30
# States in which a session does NOT expire from inactivity.
#
# A session blocked waiting for you stops emitting hooks — that is exactly what
# "blocked" means. Under the 30-second rule it counted as inactive and vanished
# from the screen, with the clock taking its place. The state that most needs
# to be seen was the first one to disappear.
#
# These stay until you answer, until another event overwrites them, or until
# the session dies for good. ERROR is in here too: a failure that clears itself
# in half a minute is a failure you never saw.
BLOCKED = {ASKING, WAITING, ERROR}
# ...but not forever. A request left unanswered for 15 minutes is an orphaned
# request: you walked away, the session died without saying so, or the answer
# came through a path that fires no hook. A permanently blocked state stops
# being information and becomes noise — worse, noise that looks urgent.
BLOCKED_MAX_S = 15 * 60
# States in which silence means "still busy", not "stopped".
#
# A hook only fires on the EDGES of a tool: PreToolUse when it starts,
# PostToolUse when it ends. Nothing comes between them. A nine-minute test
# suite is, from the bridge's point of view, nine minutes of absolute silence —
# indistinguishable from an abandoned terminal if all you look at is the clock.
#
# That is how two working sessions disappeared from the screen at the same
# time. The mascot went idle and then gave way to the clock, while both Claudes
# were running tests at full speed.
#
# BLOCKED just above already carries exactly this reasoning for whoever is
# waiting on YOU. It holds equally for whoever is waiting on a TOOL: in both
# cases the lack of news IS the signature of the state, not the absence of one.
BUSY = {TOOL, WORKING}
# Its own ceiling, and larger than the blocked one: 15 minutes is a lot for a
# human to leave a request unanswered, and very little for a big build or test
# suite. Past this, the terminal probably died halfway.
BUSY_MAX_S = 45 * 60
# After this we drop it from memory: the terminal probably died without firing
# SessionEnd (tab closed, ssh dropped).
SESSION_DEAD_S = 3 * 3600


def _local_ips() -> set:
    """Every address of this machine, so we never mistake one for the board."""
    import socket as _s
    try:
        return {i[4][0] for i in _s.getaddrinfo(_s.gethostname(), None)}
    except OSError:
        return set()


def _new_session() -> dict:
    return {"status": IDLE, "detail": "", "model": "", "project": "",
            "last_event": 0.0, "done_at": 0.0, "provider": "claude", "id": "",
            "tools": {}, "app": "", "pane": ""}


# Events that mean a pending permission prompt was answered somewhere else —
# at the terminal. PreToolUse is NOT one of them: it fires before the prompt,
# and arriving through an async hook it can land after the prompt registered.
RESOLVES_PERM = {"UserPromptSubmit", "PostToolUse", "PostToolUseFailure",
                 "Stop", "StopFailure", "SessionEnd", "Interrupt"}

# What the single-screen board may show in its addons column, in this order
# unless ~/.wisp/config.json says otherwise ("board_addons").
ADDONS = ("clock", "weather", "spotify", "calendar")

# A board that asked for ?dash=1 this recently can take a tap. Older than that,
# nobody is looking at buttons, and holding a prompt would only delay it.
BOARD_LIVE_S = 5.0


def _board_text(value: str, size: int) -> str:
    """Text for the board's extras: plain ASCII, accents folded (Diário ->
    Diario), anything else as "?".

    The board's Montserrat faces carry ASCII only — an accented letter is drawn
    as an empty box. Calendar titles and song names are where that shows up
    first, in Portuguese. Only the board-only fields go through here: the Mac
    app draws accents fine and keeps them."""
    folded = "".join(ch for ch in unicodedata.normalize("NFKD", str(value))
                     if not unicodedata.combining(ch))
    return folded.encode("ascii", "replace").decode("ascii")[:size]


def _cal_entry(c: dict, now: float) -> dict:
    """An event as the board's calendar card wants it: "at" HH:MM, "in"
    minutes until it starts (negative = in progress, minutes left), "w" = ""
    today, "tomorrow", or a weekday."""
    if c["start"] > now:
        mins = int((c["start"] - now + 59) // 60)
    else:
        mins = -int((c["end"] - now + 59) // 60)
    start = time.localtime(c["start"])
    days = (datetime.date(*start[:3]) - datetime.date(*time.localtime(now)[:3])).days
    word = "" if days <= 0 else "tomorrow" if days == 1 else time.strftime("%a", start)
    return {"t": _board_text(c["t"], 39), "at": time.strftime("%H:%M", start),
            "in": mins, "w": word}


def _perm_summary(tool: str, tool_input, cwd: str) -> str:
    """One line for the board saying WHAT is being allowed, not just which tool."""
    ti = tool_input if isinstance(tool_input, dict) else {}
    if tool == "Bash":
        what = ti.get("command") or ""
    elif tool in ("Edit", "Write", "MultiEdit", "NotebookEdit", "Read"):
        what = str(ti.get("file_path") or ti.get("notebook_path") or "")
        if cwd and what.startswith(cwd.rstrip("/") + "/"):
            what = what[len(cwd.rstrip("/")) + 1:]
    elif tool == "WebFetch":
        what = ti.get("url") or ""
    elif tool == "WebSearch":
        what = ti.get("query") or ""
    else:
        what = ti.get("description") or ti.get("prompt") or ""
    return _wire_text(" ".join(str(what).split()), 71)


def _wire_text(value: str, size: int) -> str:
    """Fit the firmware's byte arrays without splitting a UTF-8 character."""
    return value.encode("utf-8")[:size].decode("utf-8", errors="ignore")


class State:
    def __init__(self):
        self.lock = threading.Lock()
        # session_id -> dict. There used to be a single global state; the
        # session_id arrived in every hook and was ignored. Now it is the key.
        self.sessions = {}
        self.events_seen = 0
        self.usage = {}
        self.usage_at = 0.0
        # Usage over the 5h and 7d windows, computed from the transcripts.
        # It exists because Claude Code's limits cache can go stale (seen: 3
        # days) and there is no local way to force it to refresh.
        self.windows = {}
        # Limits fetched LIVE by the menu bar app, which has its own keychain
        # access. Takes precedence over Claude Code's on-disk cache, which is
        # only rewritten when something triggers a fetch — seen stuck 3 days.
        #
        # Loaded from disk on boot, on purpose: restarting the bridge is not a
        # reason to forget a reading. The app restarts the bridge whenever it
        # is relaunched, and starting empty meant falling straight back to a
        # two-day-old cache showing windows that had already reset.
        self.live_limits, self.live_limits_at = limits.load_live()
        self.limits_error = ""
        self.codex = codex_limits.Collector()
        # Who was the last NON-local client to fetch /state, and when. That is
        # how we know the board is alive: it is the only thing fetching from
        # outside. The menu bar app reads this to show the link.
        self.board_ip = ""
        self.board_at = 0.0
        # The board's battery charge. It measures on the AXP2101 and sends it
        # along with the /state request; we only store it here. -1 = never
        # reported (board on the cable, old firmware, or no cell installed).
        self.board_bat = -1
        self.board_bat_chg = False
        # How many tasks have finished. The menu bar app watches this counter
        # to know WHEN it is worth asking Anthropic for the limits: the number
        # only moves when you consume, so asking right after consuming is the
        # only moment the answer can be different.
        self.tasks_done = 0
        self.started_at = time.time()
        # Parade: shows each state for a few seconds, so you can check the
        # visuals without provoking eight real situations. It expires on its
        # own — a demo mode left running becomes a lie on the screen.
        self.parade_until = 0.0
        self.parade_secs = 10.0
        # Permission prompts held for the board (id -> entry), see wait_board().
        self.perms = {}
        # When a board last asked for the single-screen payload.
        self.board_dash_at = 0.0
        # The next meeting, as the menu bar app read it from the Calendar, and
        # why there is none when the app cannot read it ("access").
        self.cal = None
        self.cal_err = ""
        self.cal_at = 0.0

    def apply(self, payload: dict, provider: str = "claude", app: str = "", pane: str = "") -> None:
        """Translate provider hooks without letting sessions overwrite each other."""
        if not isinstance(payload, dict) or provider not in providers.NAMES:
            return
        ev = payload.get("hook_event_name") or ""
        if not isinstance(ev, str) or ev not in {"SessionStart", "SessionEnd", "UserPromptSubmit", "PreToolUse",
                      "PostToolUse", "PostToolUseFailure", "Notification", "PermissionRequest",
                      "Stop", "StopFailure", "TaskCompleted", "Interrupt", "PreCompact",
                      "PostCompact", "SubagentStart", "SubagentStop"}:
            return
        now = time.time()

        raw_sid = payload.get("session_id")
        if not isinstance(raw_sid, str) or not raw_sid:
            return
        sid = f"{provider}:{raw_sid}"

        with self.lock:
            self.events_seen += 1
            ss = self.sessions.setdefault(sid, _new_session())
            ss["provider"], ss["id"] = provider, sid
            ss["last_event"] = now
            if app:
                ss["app"] = app
            if pane:
                ss["pane"] = pane

            if ev in RESOLVES_PERM:
                # Answered at the terminal: release the held hook, no decision.
                for e in self.perms.values():
                    if e["sid"] == sid:
                        e["ev"].set()

            cwd = payload.get("cwd")
            if isinstance(cwd, str) and cwd:
                ss["project"] = cwd.rstrip("/").split("/")[-1]
            model = payload.get("model")
            if isinstance(model, dict):
                model = model.get("id")
            if isinstance(model, str) and model:
                ss["model"] = model

            if ev == "SessionEnd":
                # The session really ended: disappear from the screen instead
                # of becoming a ghost idle mascot.
                self.sessions.pop(sid, None)
                return

            if ev == "UserPromptSubmit":
                ss["status"], ss["detail"] = WORKING, "thinking"
                ss["tools"].clear()
            elif ev == "PreToolUse":
                tool = str(payload.get("tool_name") or "tool")
                if provider == "codex" and isinstance(payload.get("tool_use_id"), str):
                    ss["tools"][payload["tool_use_id"]] = tool
                if tool in BLOCKING_TOOLS:
                    # Claude is not working: it is blocked waiting for you.
                    ss["status"] = ASKING
                    ss["detail"] = _question_label(tool, payload.get("tool_input"))
                else:
                    ss["status"], ss["detail"] = TOOL, tool
            elif ev == "PostToolUse":
                ss["status"], ss["detail"] = WORKING, "processing"
                if provider == "codex":
                    ss["tools"].pop(str(payload.get("tool_use_id")), None)
                    if ss["tools"]:
                        pending = list(ss["tools"].values())
                        ss["status"] = ASKING if any(t in BLOCKING_TOOLS for t in pending) else TOOL
                        ss["detail"] = "question" if ss["status"] == ASKING else pending[-1]
            elif ev == "PostToolUseFailure":
                ss["status"] = ERROR
                ss["detail"] = str(payload.get("tool_name") or "failed")
            elif ev in ("Notification", "PermissionRequest"):
                ss["status"] = WAITING
                ss["detail"] = _notification_label(payload.get("message")) if provider == "claude" else str(payload.get("tool_name") or "permission")
            elif ev in ("Stop", "TaskCompleted"):
                ss["status"], ss["detail"] = DONE, "done"
                ss["tools"].clear()
                ss["done_at"] = now
                # This counter drives the Anthropic fetch schedule in the Mac app.
                if provider == "claude":
                    self.tasks_done += 1
            elif ev == "StopFailure":
                ss["status"], ss["detail"] = ERROR, "error"
            elif ev == "Interrupt":
                ss["status"], ss["detail"] = IDLE, "interrupted"
                ss["tools"].clear()
            elif ev == "SessionStart":
                if payload.get("source") != "compact":
                    ss["status"], ss["detail"] = IDLE, "ready"
            elif ev in ("PreCompact", "PostCompact"):
                ss["status"], ss["detail"] = WORKING, "compacting" if ev == "PreCompact" else "thinking"
            elif ev in ("SubagentStart", "SubagentStop"):
                ss["status"], ss["detail"] = WORKING, "subagent"

    PARADE_ORDER = [IDLE, WORKING, TOOL, ASKING, WAITING, DONE, ERROR]

    def snapshot(self, groups: list | None = None, for_app: bool = False) -> dict:
        """Lean payload for the board — an ESP32 parsing JSON, no fat."""
        now = time.time()
        groups = self.provider_limits() if groups is None else groups
        with self.lock:
            if now < self.parade_until:
                i = int((now - (self.parade_until - self._parade_total))
                        / self.parade_secs) % len(self.PARADE_ORDER)
                st = self.PARADE_ORDER[i]
                left = int(self.parade_until - now)
                return {"s": [{"st": st, "dt": st, "pj": f"demo {left}s",
                               "md": "", "age": 0}],
                        "n": 1, "age": 0, "reqs": 0, "tok_out": 0,
                        "clk": time.strftime("%H:%M"), "day": time.strftime("%a %d %b"),
                        "rest": 0, "lim": [], "lim_age": -1, "peak": -1,
                        "lim_src": ""}

            # Clean out sessions whose terminal died without saying so.
            for sid in [k for k, v in self.sessions.items()
                        if now - v["last_event"] > SESSION_DEAD_S]:
                del self.sessions[sid]

            # Only the ACTIVE ones go to the screen. The rest stay in memory
            # (they come back on their own on a new event), they just do not
            # show.
            alive = [v for v in self.sessions.values()
                     if now - v["last_event"] <= SESSION_ACTIVE_S
                     or (v["status"] in BLOCKED
                         and now - v["last_event"] <= BLOCKED_MAX_S)
                     or (v["status"] in BUSY
                         and now - v["last_event"] <= BUSY_MAX_S)]
            # Most recent first: with little room, whoever is working now
            # matters more than whoever stopped 25 seconds ago.
            ordered = sorted(alive, key=lambda v: -v["last_event"])[:MAX_SESSIONS]

            sessions = []
            for v in ordered:
                status, detail = v["status"], v["detail"]
                # "done" decays to idle on its own
                if status == DONE and now - v["done_at"] > DONE_LINGER_S:
                    status, detail = IDLE, ""
                # We no longer demote to idle because of silence.
                #
                # This used to say: WORKING/TOOL quiet for more than
                # STALE_AFTER_S (3 min) became IDLE, justified as "it is not
                # really running". The justification was false — a long tool
                # emits no hook, and that was the most common cause of silence.
                #
                # The BUSY_MAX_S ceiling already covers the terminal that died
                # halfway: it drops out of the list entirely, instead of
                # becoming an idle mascot lying that nothing is happening.
                sessions.append({
                    **({"id": v["id"]} if for_app else {}),
                    "pr": v["provider"],
                    "st": status,
                    "dt": _wire_text(detail, 39),
                    "pj": _wire_text(v["project"], 24),
                    "md": _wire_text(v["model"].replace("claude-", ""), 20),
                    "age": int(now - v["last_event"]),
                })

            u = self.usage.get("total", {})
            # Silence since the last event of ANY session, alive or not.
            #
            # This number used to come only from the ACTIVE ones, so it turned
            # into -1 at the exact instant the list emptied — that is, it
            # vanished right when it starts to matter. It is what the board
            # uses to count down to the clock, so it has to keep existing after
            # the mascot leaves.
            last_any = max((v["last_event"] for v in self.sessions.values()),
                         default=0.0)

        # -1 = no session known since the bridge came up. It is not "idle for
        # zero seconds"; it is "there is nothing to wait for", and the board
        # treats it that way.
        idle_age = int(now - last_any) if last_any else -1

        snap = {
            "s": sessions,
            "n": len(sessions),
            "age": idle_age,
            "reqs": u.get("requests", 0),
            "tok_out": u.get("output", 0),
        }

        # Clock: we send it preformatted so the ESP32 does no calendar maths.
        # Pure ASCII — the LVGL fonts have no accents.
        snap["clk"] = time.strftime("%H:%M")
        snap["day"] = time.strftime("%a %d %b")
        snap["rest"] = REST_S

        if (wx := WEATHER.read()):
            snap["wx"] = wx

        snap.update(providers.board_pages(groups))
        snap["lim_pr"] = "mixed"

        return snap

    def provider_limits(self) -> list:
        return [providers.pack("claude", self.subscription_limits(), self.limits_error),
                providers.pack("codex", self.codex.snapshot())]

    def subscription_limits(self) -> dict:
        """
        Subscription limits, from whichever source read them MOST RECENTLY.

        There are two: what the app fetched live, and Claude Code's on-disk
        cache. The app can only fetch because it has its own keychain access,
        through the macOS API and with your consent — the bridge never sees the
        credential, which is why it can still run on its own in a terminal.

        The rule used to be a deadline: past 10 minutes the live reading
        "stopped counting" and we fell back to the cache. It was the wrong
        rule, and it is what produced the bug this replaces. The app only
        refreshes every 10 min while you are spending and up to an hour when
        you are not, so the live reading expired BEFORE it was renewed — and
        what took its place was Claude Code's cache, which had been sitting
        untouched for 43 hours with every window past its reset. The panel
        spent most of the day showing "cache from 1d" and a frozen 52%.

        A deadline answers the wrong question. What matters is not whether a
        reading is old, it is whether anything KNOWS BETTER. Between two
        readings the newer one wins, and its age is reported so nobody has to
        take it on faith. A live reading half an hour old only misses what you
        spent in that half hour; the cache underneath misses two days.
        """
        with self.lock:
            live, fetched = self.live_limits, self.live_limits_at
        cache = limits.read()
        if live:
            r = limits.normalize(live, int(max(0, time.time() - fetched)))
            if r.get("ok") and fetched >= cache.get("fetched_at", 0):
                r["source"] = "live"
                return r
        if cache.get("ok"):
            cache["source"] = "cache"
        return cache

    def refresh_usage(self) -> None:
        """Recomputes today's usage in the background."""
        while True:
            try:
                r = usage.collect(since_days=1)
                if "error" not in r:
                    with self.lock:
                        self.usage = r
                        self.usage_at = time.time()
                j = rolling.calculate()
                if j.get("ok"):
                    with self.lock:
                        self.windows = j
            except Exception as exc:  # never take the server down over stats
                print(f"[usage] failed: {exc}", file=sys.stderr)
            time.sleep(USAGE_REFRESH_S)

    # —— the single-screen board's extras ——

    def wait_board(self, payload: dict) -> dict:
        """
        Holds a Claude Code permission prompt until the board answers.

        Returns the hookSpecificOutput approve.sh prints, or {} for "no
        decision" — which lets the normal prompt carry on. {} comes back at once
        when no board is polling for buttons: holding a prompt nobody can see
        would only delay it.

        The wait never holds the lock: the board's /state polls, and the very
        tap that ends this wait, need it.
        """
        sid = payload.get("session_id")
        if not isinstance(sid, str) or not sid:
            return {}
        cwd = str(payload.get("cwd") or "")
        tool = str(payload.get("tool_name") or "tool")
        now = time.time()
        with self.lock:
            if now - self.board_dash_at > BOARD_LIVE_S:
                return {}
            pid = secrets.token_urlsafe(9)
            entry = {"id": pid, "sid": f"claude:{sid}", "at": now,
                     "tool": _wire_text(tool, 19),
                     "what": _perm_summary(tool, payload.get("tool_input"), cwd),
                     "pj": _wire_text(cwd.rstrip("/").split("/")[-1], 27),
                     "ev": threading.Event(), "ok": None}
            self.perms[pid] = entry
        wait = float(config.read().get("approve_wait_s") or 30)
        entry["ev"].wait(max(1.0, min(wait, 290.0)))
        with self.lock:
            self.perms.pop(pid, None)
        if entry["ok"] is None:
            return {}
        decision = {"behavior": "allow"} if entry["ok"] else \
                   {"behavior": "deny", "message": "Denied from the Wisp board."}
        return {"hookSpecificOutput": {"hookEventName": "PermissionRequest",
                                       "decision": decision}}

    def decide(self, pid: str, ok: bool) -> bool:
        with self.lock:
            e = self.perms.get(pid)
            if not e or e["ok"] is not None:
                return False
            e["ok"] = bool(ok)
        e["ev"].set()
        return True

    def set_calendar(self, payload: dict) -> None:
        ev, err = None, str(payload.get("err") or "")[:15]
        try:
            if not err and payload.get("start") is not None:
                ev = {"t": str(payload.get("t") or ""), "start": float(payload["start"]),
                      "end": float(payload.get("end") or payload["start"])}
        except (TypeError, ValueError):
            ev = None
        with self.lock:
            self.cal, self.cal_err, self.cal_at = ev, err, time.time()

    def calendar(self) -> dict | None:
        """
        The board's calendar card. None = the feed works and there is nothing
        in the next 24 hours. Otherwise either the event — "in" = minutes until
        it starts, negative = in progress (minutes left); "w" = "" today,
        "tomorrow", or a weekday — or {"err": ...} saying WHY there is none to
        show: "access" (the app may not read the Calendar) or "off" (nothing
        from the app for 15 min; it publishes every minute).

        "No meetings" on the screen used to cover all three. A card that says
        you are free when it simply cannot see is worse than no card.
        """
        with self.lock:
            c, err, at = self.cal, self.cal_err, self.cal_at
        now = time.time()
        # Two sources: the Mac's Calendar (through the app) and Google (the
        # secret iCal address, gcal.py). The board shows the earliest of both.
        g_conf, g_ok, g_next = GCAL.snapshot(now)
        app_ok = bool(at) and now - at <= 900 and not err
        found = [e for e in ([c] if app_ok and c else []) + ([g_next] if g_next else [])
                 if e["end"] > now]
        if found:
            return _cal_entry(min(found, key=lambda e: e["start"]), now)
        if g_conf:
            # With Google configured, the Mac's silence or missing permission is
            # beside the point; only Google failing is worth saying.
            return None if g_ok else {"err": "google"}
        if not at or now - at > 900:
            return {"err": "off"}
        if err:
            return {"err": err}
        return None

    def _active(self) -> dict:
        """The session that needs you, else the most recent one."""
        with self.lock:
            alive = sorted(self.sessions.values(), key=lambda v: -v["last_event"])
            for v in alive:
                if v["status"] in (WAITING, ASKING):
                    return dict(v)
            return dict(alive[0]) if alive else {}

    def addons(self) -> dict:
        wanted = config.read().get("board_addons") or list(ADDONS)
        out = {"ad": [a for a in wanted if a in ADDONS][:len(ADDONS)],
               "mc": MACROS.snapshot()}
        if (sp := MUSIC.snapshot()):
            out["sp"] = {**sp, "t": _board_text(sp["t"], 47), "a": _board_text(sp["a"], 39)}
        if (cal := self.calendar()):
            out["cal"] = cal
        with self.lock:
            pending = sorted(self.perms.values(), key=lambda e: e["at"])
            if pending:
                e = pending[0]
                out["perm"] = {"id": e["id"], "tool": _board_text(e["tool"], 19),
                               "what": _board_text(e["what"], 71), "pj": _board_text(e["pj"], 27)}
        return out


STATE = State()
WEATHER = weather.Weather()
# macOS's Now Playing; Spotify through AppleScript when it cannot (nowplaying.py).
MUSIC = nowplaying.NowPlaying()
GCAL = gcal.GoogleCalendar()
# Rebuilt from config.json in main(); built-ins only until then (and in tests).
MACROS = macros.Macros()


class Handler(BaseHTTPRequestHandler):
    def _send(self, code: int, body: dict) -> None:
        raw = json.dumps(body, separators=(",", ":"), ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _local(self) -> bool:
        ip = self.client_address[0]
        return ip.startswith("127.") or ip == "::1"

    def _authorized(self) -> bool:
        """
        Anything coming from outside has to present the token.

        The bridge listens on 0.0.0.0 out of necessity: the board talks to it
        over the network. Without this check, anyone on the same network —
        coworking space, café, office — could read project names and usage
        volume just by pointing a browser at it. The menu bar app runs on the
        machine itself and is therefore exempt.
        """
        if self._local():
            return True
        if not config.read().get("require_token"):
            return True   # explicitly open mode (board on old firmware)
        return self._token_ok()

    def _token_ok(self) -> bool:
        expected = config.read().get("token") or ""
        given = self.headers.get("X-Wisp-Token") or ""
        if not given:
            # ?t= exists so you can test from a browser.
            given = (parse_qs(urlparse(self.path).query).get("t") or [""])[0]
        # compare_digest: constant-time comparison, so the token does not leak
        # character by character through response timing.
        return bool(expected) and secrets.compare_digest(given, expected)

    def _json_body(self) -> dict:
        try:
            n = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(n) or b"{}")
            return body if isinstance(body, dict) else {}
        except (ValueError, json.JSONDecodeError):
            return {}

    def do_GET(self):
        route = urlparse(self.path).path

        if not self._authorized():
            self._send(401, {"error": "token"})
            return

        if route == "/parade":
            if not self._local():
                self._send(403, {"error": "local only"})
                return
            q = parse_qs(urlparse(self.path).query)
            secs = float((q.get("s") or ["10"])[0])
            with STATE.lock:
                STATE.parade_secs = secs
                STATE._parade_total = secs * len(STATE.PARADE_ORDER)
                STATE.parade_until = time.time() + STATE._parade_total
            self._send(200, {"ok": True, "seconds": STATE._parade_total})
            return

        if route == "/state":
            # Only something from OUTSIDE this machine counts as "the board".
            #
            # It used to be enough not to be 127.0.0.1, so any test of mine over
            # the LAN IP was recorded as if it were the board — the panel said
            # it was alive when it was really just me knocking. A diagnostic
            # that lies is worse than no diagnostic.
            ip = self.client_address[0]
            q = parse_qs(urlparse(self.path).query)
            # The single-screen board asks for its extras. The 480x480 ones do
            # not, and keep getting the lean payload their RAM budget was
            # measured against.
            dash = q.get("dash") == ["1"]
            if not self._local() and ip not in _local_ips():
                # The charge rides along on this same request, as a query. We
                # only accept it from something we already recognise as the
                # board, for the same reason as the block above: a number
                # planted by another machine would become a false diagnostic.
                bat = chg = None
                try:
                    if "bat" in q:
                        bat = int(q["bat"][0])
                        # Outside 0-100 is not a reading, it is a fault. Drop
                        # it instead of propagating: better to keep the last
                        # good value.
                        if not 0 <= bat <= 100:
                            bat = None
                    if "chg" in q:
                        chg = q["chg"][0] == "1"
                except (ValueError, IndexError):
                    bat = chg = None
                with STATE.lock:
                    STATE.board_ip = ip
                    STATE.board_at = time.time()
                    if "bat" not in q:
                        # A board with no battery gauge (the P4 has no PMIC)
                        # never sends one. Keeping the last value would show
                        # the PREVIOUS board's charge on a board without a cell.
                        STATE.board_bat = -1
                    elif bat is not None:
                        STATE.board_bat = bat
                    if chg is not None:
                        STATE.board_bat_chg = chg
                    if dash:
                        STATE.board_dash_at = STATE.board_at
            snap = STATE.snapshot()
            if dash:
                snap.update(STATE.addons())
            self._send(200, snap)
        elif route == "/art":
            # The cover the payload's sp.art names, as raw RGB565 bytes.
            art = MUSIC.cover((parse_qs(urlparse(self.path).query).get("id") or [""])[0])
            if art is None:
                self._send(404, {"error": "no art"})
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(art)))
            self.end_headers()
            self.wfile.write(art)
        elif route == "/app":
            # Menu bar app payload. Kept apart from /state on purpose: the
            # board should not carry bytes that only matter to the Mac.
            groups = STATE.provider_limits()
            snap = STATE.snapshot(groups, for_app=True)
            claude = groups[0]
            now = time.time()
            with STATE.lock:
                board_ip, board_at = STATE.board_ip, STATE.board_at
                board_bat = STATE.board_bat
                board_bat_chg = STATE.board_bat_chg
                board_dash = now - STATE.board_dash_at < 60
                tasks_done = STATE.tasks_done
                started, events = STATE.started_at, STATE.events_seen
                total = STATE.usage.get("total", {})
                models = STATE.usage.get("by_model", {})
                win = dict(STATE.windows)
            self._send(200, {
                "uptime_s": int(now - started),
                "events": events,
                "board_ip": board_ip,
                # -1 = the board has never shown up since the bridge started
                "board_age_s": int(now - board_at) if board_at else -1,
                # -1 = the board never reported a charge
                "board_bat": board_bat,
                "board_bat_chg": board_bat_chg,
                "board_dash": board_dash,
                "tasks_done": tasks_done,
                "sessions": snap["s"],
                # Legacy fields remain Claude-only, including its refresh trigger.
                "limits": claude["limits"],
                "limits_age_s": claude["age_s"],
                "limits_source": claude["source"],
                "providers": groups,
                "limits_provider": snap.get("lim_pr", "claude"),
                "limits_error": STATE.limits_error,
                "peak": claude["peak"],
                "usage": total,
                "models": models,
                "weather": snap.get("wx"),
                # The app says so plainly when the network is open. A silent
                # insecure mode becomes a permanent insecure mode.
                "open_network": not config.read().get("require_token", True),
                "windows": win,
            })
        elif route == "/health":
            self._send(200, {"ok": True})
        elif route == "/debug":
            with STATE.lock:
                self._send(200, {
                    "sessions": STATE.sessions,
                    "events_seen": STATE.events_seen,
                    "usage_total": STATE.usage.get("total"),
                    "by_model": STATE.usage.get("by_model"),
                    "calendar": {"event": STATE.cal, "err": STATE.cal_err,
                                 "age_s": int(time.time() - STATE.cal_at) if STATE.cal_at else -1,
                                 "google": dict(zip(("configured", "ok", "next"),
                                                    GCAL.snapshot(time.time())))},
                    "music": MUSIC.status(),
                })
        else:
            self._send(404, {"error": "not found"})

    def do_POST(self):
        if not self._authorized():
            self._send(401, {"error": "token"})
            return
        route = urlparse(self.path).path

        if route == "/limits":
            # From inside the machine only: the menu bar app is what delivers
            # this. Accepting it from outside would let anyone on the network
            # plant false numbers on your screen.
            if not self._local():
                self._send(403, {"error": "local only"})
                return
            try:
                n = int(self.headers.get("Content-Length") or 0)
                payload = json.loads(self.rfile.read(n) or b"{}")
            except (ValueError, json.JSONDecodeError):
                self._send(400, {"error": "json"})
                return
            now = time.time()
            with STATE.lock:
                if "error" in payload:
                    # App failure: we keep the reason and do NOT touch the last
                    # good reading, which is still the best one we have.
                    STATE.limits_error = str(payload["error"])[:200]
                    fresh = False
                else:
                    STATE.live_limits = payload
                    STATE.live_limits_at = now
                    STATE.limits_error = ""
                    fresh = True
            # Outside the lock: this writes a file, and the /state the board is
            # polling every 600ms takes the same lock.
            if fresh:
                limits.save_live(payload, now)
            self._send(200, {"ok": True})
            return

        if route == "/act":
            # The board's buttons act on this Mac. The token is required from
            # outside ALWAYS, even in the explicitly open mode: reading usage
            # is one thing, approving a command or running a macro is another.
            if not self._local() and not self._token_ok():
                self._send(401, {"error": "token"})
                return
            body = self._json_body()
            a = body.get("a")
            if a == "perm":
                ok = STATE.decide(str(body.get("id") or ""), body.get("ok") is True)
            elif a == "sp":
                ok = MUSIC.control(str(body.get("c") or ""))
            elif a == "mc":
                try:
                    active = STATE._active()
                    ok = MACROS.run(int(body.get("i", -1)), active.get("app") or "",
                                    active.get("pane") or "")
                except (TypeError, ValueError):
                    ok = False
            else:
                ok = False
            self._send(200 if ok else 400, {"ok": ok})
            return

        if route in ("/perm", "/calendar"):
            # From this machine only: approve.sh and the menu bar app.
            if not self._local():
                self._send(403, {"error": "local only"})
                return
            if route == "/calendar":
                STATE.set_calendar(self._json_body())
                self._send(200, {"ok": True})
                return
            decision = STATE.wait_board(self._json_body())
            # An EMPTY body is how approve.sh says "no decision".
            raw = json.dumps(decision).encode() if decision else b""
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return

        if route not in ("/hook", "/hook/claude", "/hook/codex"):
            self._send(404, {"error": "not found"})
            return
        payload = self._json_body()
        q = parse_qs(urlparse(self.path).query)
        app = (q.get("app") or [""])[0]
        pane = (q.get("pane") or [""])[0]
        STATE.apply(payload, "codex" if route == "/hook/codex" else "claude",
                    app if macros.is_bundle_id(app) else "",
                    pane if macros.is_pane(pane) else "")
        # Empty response: the hook must not influence Claude in any way.
        self._send(200, {})

    def log_message(self, *args):
        pass  # no noise in the terminal


def _shutdown(signum=None, frame=None):
    """
    Clean exit: bring the dns-sd processes down before dying.

    Without this they become orphans of PID 1 and go on announcing a bridge
    that no longer exists — the board would find the name, connect, and get
    refused. announce.py's atexit does NOT cover this case: the default SIGTERM
    handling ends the process without going through it.
    """
    announce.stop()
    STATE.codex.stop()
    MUSIC.stop()
    sys.stdout.flush()
    sys.stderr.flush()
    # os._exit and not sys.exit: this same code is called from the thread that
    # watches the app, and there sys.exit() would only raise SystemExit in THAT
    # thread — measured, the dns-sd processes died and the server stayed up
    # answering on the port. os._exit ends the process wherever it is called.
    os._exit(0)


def _watch_parent():
    """
    If the menu bar app dies, we die with it.

    The app calls terminate() on exit, which covers the clean shutdown. It does
    not cover force-quit or a crash: measured, the bridge outlived the app and
    was re-adopted by PID 1, serving forever after.

    macOS has no PR_SET_PDEATHSIG, so we check by hand. It only engages when
    WISP_PARENT is set — running from a terminal this should not apply, because
    there the process legitimately starts with its parent already gone.
    """
    parent = os.environ.get("WISP_PARENT", "")
    if not parent.isdigit():
        return
    pid = int(parent)

    def loop():
        while True:
            time.sleep(3)
            try:
                os.kill(pid, 0)   # signal 0 sends nothing: it only tests existence
            except OSError:
                print(f"[bridge] the app (pid {pid}) is gone, shutting down",
                      file=sys.stderr)
                _shutdown()

    threading.Thread(target=loop, daemon=True).start()


def main():
    cfg = config.read()
    port = int(sys.argv[1]) if len(sys.argv) > 1 else cfg["port"]
    signal.signal(signal.SIGTERM, _shutdown)
    signal.signal(signal.SIGINT, _shutdown)
    _watch_parent()
    threading.Thread(target=STATE.refresh_usage, daemon=True).start()
    STATE.codex.start()
    WEATHER.start()
    global MACROS
    MACROS = macros.Macros(cfg.get("macros"))
    MUSIC.start()
    GCAL.start()
    # Announce the bridge under a fixed name, so the board does not depend on
    # the Mac's hostname (which macOS renames on its own on a conflict).
    announce.start(port)
    srv = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    print(f"bridge listening on 0.0.0.0:{port}")
    print(f"  board fetch : GET  /state")
    print(f"  hooks       : POST /hook")
    print(f"  inspect     : GET  /debug")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nshutting down")


if __name__ == "__main__":
    main()
