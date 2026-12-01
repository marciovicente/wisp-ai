"""
Google Calendar for the board, read from the calendar's secret iCal address.

Why the iCal address and not the Google API: the API needs an OAuth client of
your own in a Google Cloud project. The secret address is one URL, copied from
Google Calendar > Settings > (your calendar) > Integrate calendar > "Secret
address in iCal format", into ~/.wisp/config.json:

    "google_calendars": ["https://calendar.google.com/calendar/ical/.../basic.ics"]

It is a password in URL form — whoever has it reads the calendar. It lives only
in config.json (0600) and goes only to Google, through urllib inside this
process: not through curl, whose arguments any local process can list.

The feed carries every event the calendar ever had, recurrences as rules. This
module expands them (RFC 5545, the subset Google writes: FREQ DAILY / WEEKLY /
MONTHLY / YEARLY, INTERVAL, COUNT, UNTIL, BYDAY, BYMONTHDAY), drops exceptions
(EXDATE), applies moved and cancelled instances (RECURRENCE-ID), skips all-day
entries and invitations you declined, and keeps what is left of the next days.

Stdlib only (zoneinfo is in the system Python 3.9).
"""
from __future__ import annotations

import calendar as _cal
import datetime as dt
import re
import threading
import time
import urllib.request
from zoneinfo import ZoneInfo

import config

REFRESH_S = 300
TIMEOUT_S = 15
KEEP = dt.timedelta(hours=48)      # what a refresh keeps; the board shows 24h of it
WEEKDAYS = ["MO", "TU", "WE", "TH", "FR", "SA", "SU"]
MAX_STEPS = 20000                  # a malformed rule never spins forever


def _local_tz():
    return dt.datetime.now().astimezone().tzinfo


def _unfold(text: str) -> list:
    out = []
    for raw in text.replace("\r\n", "\n").split("\n"):
        if raw[:1] in (" ", "\t") and out:
            out[-1] += raw[1:]
        elif raw:
            out.append(raw)
    return out


def _prop(line: str):
    head, _, value = line.partition(":")
    name, *params = head.split(";")
    p = {}
    for item in params:
        k, _, v = item.partition("=")
        p[k.upper()] = v.strip('"')
    return name.upper(), p, value


def _text(value: str) -> str:
    return (value.replace("\\n", " ").replace("\\N", " ").replace("\\,", ",")
            .replace("\\;", ";").replace("\\\\", "\\").strip())


def _when(value: str, params: dict, local):
    """-> (aware datetime, is_date)."""
    value = value.strip()
    if params.get("VALUE") == "DATE" or (len(value) == 8 and value.isdigit()):
        return dt.datetime.strptime(value[:8], "%Y%m%d").replace(tzinfo=local), True
    if value.endswith("Z"):
        return dt.datetime.strptime(value, "%Y%m%dT%H%M%SZ").replace(tzinfo=dt.timezone.utc), False
    tz = local
    if params.get("TZID"):
        try:
            tz = ZoneInfo(params["TZID"])
        except Exception:      # unknown zone name: floating, in local time
            tz = local
    return dt.datetime.strptime(value[:15], "%Y%m%dT%H%M%S").replace(tzinfo=tz), False


def _duration(value: str) -> dt.timedelta:
    m = re.match(r"^([+-])?P(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?$",
                 value.strip())
    if not m:
        return dt.timedelta(0)
    sign, w, d, h, mi, s = m.groups()
    td = dt.timedelta(weeks=int(w or 0), days=int(d or 0), hours=int(h or 0),
                      minutes=int(mi or 0), seconds=int(s or 0))
    return -td if sign == "-" else td


def parse(text: str, local=None):
    """An iCal feed -> (list of VEVENT dicts, calendar name). VALARMs skipped."""
    local = local or _local_tz()
    events, cur, nested, calname = [], None, 0, ""
    for line in _unfold(text):
        name, p, value = _prop(line)
        if cur is None:
            if name == "X-WR-CALNAME":
                calname = value.strip().lower()
            elif name == "BEGIN" and value.strip() == "VEVENT":
                cur = {"exdates": [], "attendees": []}
            continue
        if name == "BEGIN":
            nested += 1
            continue
        if name == "END":
            if value.strip() == "VEVENT" and not nested:
                events.append(cur)
                cur = None
            else:
                nested = max(0, nested - 1)
            continue
        if nested:
            continue
        try:
            if name == "DTSTART":
                cur["start"], cur["all_day"] = _when(value, p, local)
            elif name == "DTEND":
                cur["end"] = _when(value, p, local)[0]
            elif name == "DURATION":
                cur["duration"] = _duration(value)
            elif name == "SUMMARY":
                cur["title"] = _text(value)
            elif name == "UID":
                cur["uid"] = value.strip()
            elif name == "RRULE":
                cur["rrule"] = value.strip()
            elif name == "EXDATE":
                cur["exdates"] += [_when(v, p, local)[0] for v in value.split(",") if v.strip()]
            elif name == "RECURRENCE-ID":
                cur["recurrence_id"] = _when(value, p, local)[0]
            elif name == "STATUS":
                cur["status"] = value.strip().upper()
            elif name == "ATTENDEE":
                cur["attendees"].append((value.strip().lower(), p.get("PARTSTAT", "").upper()))
        except ValueError:
            continue     # one unreadable line costs that property, not the event
    return events, calname


def _rule(s: str) -> dict:
    out = {}
    for part in s.split(";"):
        k, _, v = part.partition("=")
        out[k.upper()] = v
    return out


def _month_days(y: int, m: int, byday: list, bymonthday: list) -> list:
    last = _cal.monthrange(y, m)[1]
    days = set()
    for d in bymonthday:
        d = d if d > 0 else last + 1 + d
        if 1 <= d <= last:
            days.add(dt.date(y, m, d))
    for b in byday:
        wd = WEEKDAYS.index(b[-2:])
        hits = [dt.date(y, m, d) for d in range(1, last + 1) if dt.date(y, m, d).weekday() == wd]
        n = b[:-2]
        if n in ("", "+"):
            days.update(hits)
        else:
            k = int(n)
            if 1 <= abs(k) <= len(hits):
                days.add(hits[k - 1] if k > 0 else hits[k])
    return sorted(days)


def occurrences(start: dt.datetime, rule_text: str, win_start: dt.datetime,
                win_end: dt.datetime) -> list:
    """Starts of a recurring event that fall in [win_start, win_end].

    Each occurrence keeps the wall-clock time in the event's own zone, so a
    10:00 meeting stays at 10:00 across a DST change, as calendars do."""
    r = _rule(rule_text)
    tz, d0 = start.tzinfo, start.date()
    freq = r.get("FREQ", "")
    interval = max(1, int(r.get("INTERVAL") or 1))
    count = int(r["COUNT"]) if r.get("COUNT") else None
    until = None
    if r.get("UNTIL"):
        until, is_date = _when(r["UNTIL"], {}, tz)
        if is_date:
            until += dt.timedelta(days=1)    # a date UNTIL includes that whole day
    byday = [b for b in r.get("BYDAY", "").split(",") if b]
    bymonthday = [int(x) for x in r.get("BYMONTHDAY", "").split(",") if x]
    first = win_start.astimezone(tz).date()

    def at(day):
        return dt.datetime(day.year, day.month, day.day, start.hour, start.minute,
                           start.second, tzinfo=tz)

    if freq == "DAILY":
        cursor = d0
        if count is None and first > d0:    # jump close to the window
            cursor = d0 + dt.timedelta(days=interval * max(0, (first - d0).days // interval - 1))

        def periods():
            nonlocal cursor
            while True:
                yield [cursor]
                cursor += dt.timedelta(days=interval)
    elif freq == "WEEKLY":
        wds = [WEEKDAYS.index(b[-2:]) for b in byday] or [d0.weekday()]
        week = d0 - dt.timedelta(days=d0.weekday())           # WKST=MO
        if count is None and first > week:
            week += dt.timedelta(weeks=interval * max(0, (first - week).days // 7 // interval - 1))

        def periods():
            nonlocal week
            while True:
                yield sorted(week + dt.timedelta(days=w) for w in wds)
                week += dt.timedelta(weeks=interval)
    elif freq == "MONTHLY":
        def periods():
            y, m = d0.year, d0.month
            while True:
                yield _month_days(y, m, byday, bymonthday or ([] if byday else [d0.day]))
                m += interval
                y, m = y + (m - 1) // 12, (m - 1) % 12 + 1
    elif freq == "YEARLY":
        def periods():
            y = d0.year
            while True:
                try:
                    yield [dt.date(y, d0.month, d0.day)]
                except ValueError:       # 29 Feb in a common year
                    yield []
                y += interval
    else:
        return []

    out, n, steps = [], 0, 0
    allowed = {b[-2:] for b in byday}
    for days in periods():
        steps += 1
        if steps > MAX_STEPS:
            break
        for day in days:
            if day < d0:
                continue
            if freq == "DAILY" and allowed and WEEKDAYS[day.weekday()] not in allowed:
                continue
            occ = at(day)
            n += 1
            if (until and occ > until) or (count is not None and n > count) or occ > win_end:
                return out
            if occ >= win_start:
                out.append(occ)
    return out


def upcoming(events: list, calname: str, now: dt.datetime, keep: dt.timedelta = KEEP) -> list:
    """Timed, not cancelled, not declined events that have not ended and start
    before now + keep, earliest first, as {"t", "start", "end"} in epoch."""
    win_start, win_end = now - dt.timedelta(days=1), now + keep
    moved = {}
    for ev in events:
        if ev.get("recurrence_id") and ev.get("uid"):
            moved.setdefault(ev["uid"], set()).add(ev["recurrence_id"])

    found = []
    for ev in events:
        if "start" not in ev or ev.get("all_day"):
            continue
        length = (ev["end"] - ev["start"]) if "end" in ev else ev.get("duration", dt.timedelta(0))
        if ev.get("rrule") and not ev.get("recurrence_id"):
            skip = set(ev["exdates"]) | moved.get(ev.get("uid"), set())
            starts = [s for s in occurrences(ev["start"], ev["rrule"], win_start, win_end)
                      if s not in skip]
        else:
            starts = [ev["start"]]     # a single event, or a moved instance on its own
        for s in starts:
            found.append((s, s + length, ev))

    out = []
    for s, e, ev in found:
        if ev.get("status") == "CANCELLED" or e <= now or s > win_end:
            continue
        if calname and any(a == f"mailto:{calname}" and st == "DECLINED"
                           for a, st in ev["attendees"]):
            continue
        out.append({"t": ev.get("title", ""), "start": s.timestamp(), "end": e.timestamp()})
    out.sort(key=lambda x: x["start"])
    return out


class GoogleCalendar:
    def __init__(self):
        self.lock = threading.Lock()
        self.configured = False
        self.ok = True
        self.events: list = []

    def start(self) -> None:
        threading.Thread(target=self._loop, daemon=True).start()

    def _loop(self) -> None:
        while True:
            try:
                self.refresh()
            except Exception:     # never take the bridge down over a calendar
                pass
            time.sleep(REFRESH_S)

    def refresh(self) -> None:
        # Re-read every time: pasting the address into config.json takes effect
        # within REFRESH_S, no restart.
        urls = [u for u in (config.read(reload=True).get("google_calendars") or [])
                if isinstance(u, str) and u.startswith("https://")]
        if not urls:
            with self.lock:
                self.configured, self.ok, self.events = False, True, []
            return
        now = dt.datetime.now().astimezone()
        got, failed = [], 0
        for url in urls:
            try:
                req = urllib.request.Request(url, headers={"User-Agent": "wisp"})
                with urllib.request.urlopen(req, timeout=TIMEOUT_S) as resp:
                    text = resp.read().decode("utf-8", "replace")
                evs, calname = parse(text)
                got += upcoming(evs, calname, now)
            except Exception:
                failed += 1
        got.sort(key=lambda x: x["start"])
        with self.lock:
            self.configured, self.ok, self.events = True, failed < len(urls), got

    def snapshot(self, now: float, horizon_s: float = 86400):
        """(configured, ok, next event within the horizon or None)."""
        with self.lock:
            nxt = next((e for e in self.events
                        if e["end"] > now and e["start"] <= now + horizon_s), None)
            return self.configured, self.ok, nxt
