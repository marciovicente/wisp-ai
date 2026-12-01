"""Now Playing (nowplaying.py): reading the adapter's stream, the projected
position, the art id, and when Spotify through AppleScript takes over. Nothing
here runs the real adapter, perl or osascript."""
from __future__ import annotations

import json
import unittest
from unittest.mock import patch

import nowplaying
import spotify

PAYLOAD = {"title": "Song", "artist": "Artist", "playing": True,
           "bundleIdentifier": "com.spotify.client", "contentItemIdentifier": "29B6-ABC",
           "durationMicros": 200_000_000, "elapsedTimeMicros": 10_000_000,
           "timestampEpochMicros": 1_000_000_000_000_000}
T0 = 1_000_000_000.0     # PAYLOAD's timestamp, in seconds


def line(**extra) -> str:
    return json.dumps({"type": "data", "diff": False, "payload": dict(PAYLOAD, **extra)}) + "\n"


def missing() -> nowplaying.NowPlaying:
    """An instance whose adapter files do not exist: start() would spawn nothing."""
    return nowplaying.NowPlaying("/nonexistent/a.pl", "/nonexistent/A.framework")


class ParseTests(unittest.TestCase):
    def test_reads_seconds_from_micros(self):
        n = nowplaying.parse(PAYLOAD, 0)
        self.assertEqual((n["title"], n["artist"], n["playing"], n["dur"], n["pos"], n["ts"], n["id"]),
                         ("Song", "Artist", True, 200.0, 10.0, T0, "29B6-ABC"))

    def test_empty_or_untitled_is_nothing_playing(self):
        self.assertIsNone(nowplaying.parse({}, 0))
        self.assertIsNone(nowplaying.parse({"artist": "A", "playing": True}, 0))

    def test_an_item_without_an_identifier_still_gets_one(self):
        p = {k: v for k, v in PAYLOAD.items() if k != "contentItemIdentifier"}
        self.assertIn("Song", nowplaying.parse(p, 0)["id"])


class PositionTests(unittest.TestCase):
    def test_projects_while_playing_and_holds_while_paused(self):
        n = nowplaying.parse(PAYLOAD, 0)
        self.assertEqual(nowplaying.position(n, T0 + 5), 15)
        n["playing"] = False
        self.assertEqual(nowplaying.position(n, T0 + 5), 10)

    def test_follows_the_rate_and_stops_at_the_end(self):
        n = nowplaying.parse(dict(PAYLOAD, playbackRate=2.0), 0)
        self.assertEqual(nowplaying.position(n, T0 + 5), 20)
        self.assertEqual(nowplaying.position(n, T0 + 1000), 200)

    def test_without_a_timestamp_it_projects_from_the_reading(self):
        p = {k: v for k, v in PAYLOAD.items() if k != "timestampEpochMicros"}
        self.assertEqual(nowplaying.position(nowplaying.parse(p, 500.0), 503.0), 13)


class ArtIdTests(unittest.TestCase):
    def test_short_stable_and_per_item(self):
        cid = "29B660DD-D668-4AA8-AC2C-34EAB4BF550B"
        self.assertLessEqual(len(nowplaying.art_id(cid)), 11)     # the board's sp_art[12]
        self.assertEqual(nowplaying.art_id(cid), nowplaying.art_id(cid))
        self.assertNotEqual(nowplaying.art_id(cid), nowplaying.art_id("another"))


class StreamTests(unittest.TestCase):
    def test_board_keys_are_unchanged(self):
        m = missing()
        m._feed(line())
        self.assertEqual(set(m.snapshot()), {"t", "a", "p", "pos", "dur", "art"})

    def test_art_that_arrives_later_is_picked_up_once(self):
        m = missing()
        cover = bytes(32768)
        with patch("spotify.cover_from_bytes", return_value=cover) as conv:
            m._feed(line())
            self.assertEqual(m.snapshot()["art"], "")       # no picture yet: none promised
            m._feed(line(artworkData="aGVsbG8="))
            m._feed(line(artworkData="aGVsbG8=", elapsedTimeMicros=20_000_000))
        conv.assert_called_once_with(b"hello")              # once per item, not per payload
        aid = m.snapshot()["art"]
        self.assertEqual(aid, nowplaying.art_id("29B6-ABC"))
        self.assertEqual(m.cover(aid), cover)

    def test_lines_it_cannot_read_are_skipped(self):
        m = missing()
        for ln in ("not json\n", line(), "[]\n"):
            m._feed(ln)
        self.assertEqual(m.snapshot()["t"], "Song")


class ControlTests(unittest.TestCase):
    def test_commands_go_to_now_playing_by_mediaremote_id(self):
        m = missing()
        m._feed(line())
        with patch("subprocess.run") as run:
            self.assertTrue(m.control("next"))
            self.assertEqual(run.call_args[0][0],
                             ["/usr/bin/perl", "/nonexistent/a.pl", "/nonexistent/A.framework", "send", "4"])
            self.assertFalse(m.control("rm -rf"))
            self.assertEqual(run.call_count, 1)

    def test_with_nothing_on_now_playing_they_go_to_spotify(self):
        m = missing()
        with patch.object(m.spotify, "control", return_value=True) as sp:
            self.assertTrue(m.control("playpause"))
            sp.assert_called_once_with("playpause")


class FallbackTests(unittest.TestCase):
    def test_gives_up_only_on_repeated_deaths_within_the_window(self):
        self.assertFalse(nowplaying.gave_up([T0 - 1, T0], T0))
        self.assertTrue(nowplaying.gave_up([T0 - 6, T0 - 2, T0], T0))
        self.assertFalse(nowplaying.gave_up([T0 - 300, T0 - 150, T0], T0))

    def test_a_missing_adapter_spawns_nothing(self):
        m = missing()
        with patch("subprocess.Popen") as popen, patch.object(m.spotify, "start"):
            m.start()
        popen.assert_not_called()
        self.assertEqual(m.status()["adapter"], "adapter missing")
        self.assertEqual(m.status()["source"], "spotify via applescript")

    def test_an_adapter_that_keeps_dying_is_given_up(self):
        m = missing()
        with patch("subprocess.Popen", side_effect=OSError("no perl")), patch("time.sleep"):
            m._loop()       # returns once it gives up
        self.assertEqual(len(m.deaths), nowplaying.DEATHS)
        self.assertIn("exited", m.status()["adapter"])

    def test_empty_now_playing_hands_the_board_to_applescript(self):
        m = missing()
        with patch.object(m.spotify, "snapshot", return_value={"t": "via AppleScript"}):
            self.assertEqual(m.snapshot(), {"t": "via AppleScript"})
            self.assertTrue(m.spotify.wanted())
            m._feed(line())
            self.assertEqual(m.snapshot()["t"], "Song")
            self.assertFalse(m.spotify.wanted())
            self.assertEqual(m.status()["source"], "now playing (com.spotify.client)")

    def test_applescript_stays_idle_while_not_wanted(self):
        s = spotify.Spotify(wanted=lambda: False)
        with patch("subprocess.run") as run:
            s._poll()
        run.assert_not_called()
        self.assertIsNone(s.snapshot())


if __name__ == "__main__":
    unittest.main()
