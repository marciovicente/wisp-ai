"""Google Calendar via the secret iCal address: parsing and recurrence."""
from __future__ import annotations

import datetime as dt
import unittest
from zoneinfo import ZoneInfo

import gcal

SP = ZoneInfo("America/Sao_Paulo")

FEED = """BEGIN:VCALENDAR
X-WR-CALNAME:me@example.com
BEGIN:VEVENT
DTSTART;TZID=America/Sao_Paulo:20260105T100000
DTEND;TZID=America/Sao_Paulo:20260105T101500
RRULE:FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR
EXDATE;TZID=America/Sao_Paulo:20261202T100000
SUMMARY:Alinhamento Di\xe1rio
UID:daily@x
BEGIN:VALARM
TRIGGER:-PT10M
SUMMARY:not an event title
END:VALARM
END:VEVENT
BEGIN:VEVENT
UID:daily@x
RECURRENCE-ID;TZID=America/Sao_Paulo:20261203T100000
DTSTART;TZID=America/Sao_Paulo:20261203T110000
DTEND;TZID=America/Sao_Paulo:20261203T111500
SUMMARY:Alinhamento (moved)
END:VEVENT
BEGIN:VEVENT
UID:allday@x
DTSTART;VALUE=DATE:20261201
DTEND;VALUE=DATE:20261202
SUMMARY:Feriado
END:VEVENT
BEGIN:VEVENT
UID:declined@x
DTSTART:20261201T120000Z
DTEND:20261201T123000Z
SUMMARY:Declined thing
ATTENDEE;CN=Me;PARTSTAT=DECLINED:mailto:me@example.com
END:VEVENT
BEGIN:VEVENT
UID:cancel@x
DTSTART:20261201T150000Z
DTEND:20261201T153000Z
SUMMARY:Cancelled
STATUS:CANCELLED
END:VEVENT
END:VCALENDAR
"""


def at(*a):
    return dt.datetime(*a, tzinfo=SP)


class GoogleCalendarTests(unittest.TestCase):
    def setUp(self):
        self.events, self.calname = gcal.parse(FEED, local=SP)

    def titles(self, now, keep=gcal.KEEP):
        return [(dt.datetime.fromtimestamp(e["start"], SP).strftime("%d %H:%M"), e["t"])
                for e in gcal.upcoming(self.events, self.calname, now, keep)]

    def test_the_night_before_shows_tomorrows_daily(self):
        self.assertEqual(self.titles(at(2026, 11, 30, 22, 16)),
                         [("01 10:00", "Alinhamento Di\xe1rio")])

    def test_exception_and_moved_instance(self):
        self.assertEqual(self.titles(at(2026, 12, 2, 22, 0)),
                         [("03 11:00", "Alinhamento (moved)"), ("04 10:00", "Alinhamento Di\xe1rio")])

    def test_weekend_has_no_weekday_daily(self):
        self.assertEqual(self.titles(at(2026, 12, 5, 9, 0), dt.timedelta(hours=24)), [])

    def test_an_event_in_progress_still_counts(self):
        self.assertEqual(self.titles(at(2026, 12, 1, 10, 5), dt.timedelta(hours=1)),
                         [("01 10:00", "Alinhamento Di\xe1rio")])

    def test_count_and_monthly_nth_weekday(self):
        start = at(2026, 11, 29, 10, 0)
        got = gcal.occurrences(start, "FREQ=DAILY;COUNT=3", at(2026, 11, 1), at(2026, 12, 31))
        self.assertEqual([d.day for d in got], [29, 30, 1])
        got = gcal.occurrences(at(2026, 1, 5, 9, 0), "FREQ=MONTHLY;BYDAY=1MO",
                               at(2026, 12, 1), at(2026, 12, 31))
        self.assertEqual([(d.month, d.day) for d in got], [(12, 7)])

    def test_until_as_a_date_includes_that_day(self):
        got = gcal.occurrences(at(2026, 11, 28, 10, 0), "FREQ=DAILY;UNTIL=20261130",
                               at(2026, 11, 1), at(2026, 12, 31))
        self.assertEqual([d.day for d in got], [28, 29, 30])

    def test_snapshot_respects_the_horizon(self):
        g = gcal.GoogleCalendar()
        g.configured, g.ok = True, True
        g.events = gcal.upcoming(self.events, self.calname, at(2026, 11, 30, 22, 16))
        now = at(2026, 11, 30, 22, 16).timestamp()
        self.assertEqual(g.snapshot(now)[2]["t"], "Alinhamento Di\xe1rio")
        self.assertIsNone(g.snapshot(now, horizon_s=3600)[2])


if __name__ == "__main__":
    unittest.main()
