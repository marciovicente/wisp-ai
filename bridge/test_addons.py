"""The single-screen board's extras: Spotify parsing and covers, macros, the
permission hand-off and the calendar."""
from __future__ import annotations

import struct
import threading
import time
import unittest
from unittest.mock import patch

import macros
import server
import spotify


def bmp(pixels, w, h, bpp=24):
    """A bottom-up BMP from top-down rows of (r, g, b)."""
    step = bpp // 8
    row = (w * step + 3) & ~3
    body = bytearray()
    for y in reversed(range(h)):
        line = bytearray()
        for (r, g, b) in pixels[y]:
            line += bytes([b, g, r] + ([255] if bpp == 32 else []))
        body += line + bytes(row - len(line))
    header = b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54)
    info = struct.pack("<IiiHHIIiiII", 40, w, h, 1, bpp, 0, len(body), 0, 0, 0, 0)
    return header + info + bytes(body)


class SpotifyTests(unittest.TestCase):
    def test_parse_reads_a_comma_decimal_position(self):
        n = spotify.parse("playing\tSong\tArtist\t215000\t63,5\thttps://x/y\tspotify:track:1\n")
        self.assertEqual((n["title"], n["dur"], n["pos"]), ("Song", 215, 63.5))

    def test_parse_rejects_stopped_and_empty(self):
        self.assertIsNone(spotify.parse("stopped"))
        self.assertIsNone(spotify.parse(""))

    def test_bmp_becomes_little_endian_rgb565_top_row_first(self):
        px = [[(255, 0, 0), (0, 255, 0)], [(0, 0, 255), (255, 255, 255)]]
        for bpp in (24, 32):
            out = spotify.bmp_to_rgb565(bmp(px, 2, 2, bpp))
            vals = struct.unpack("<4H", out)
            self.assertEqual(vals, (0xF800, 0x07E0, 0x001F, 0xFFFF), bpp)

    def test_snapshot_projects_the_position_while_playing(self):
        s = spotify.Spotify()
        s.now = {"state": "playing", "title": "T", "artist": "A", "dur": 100, "pos": 10.0,
                 "art_url": "", "id": "x"}
        s.at = time.time() - 5
        self.assertEqual(s.snapshot()["pos"], 15)
        s.now["state"] = "paused"
        self.assertEqual(s.snapshot()["pos"], 10)

    def test_unknown_command_is_refused_without_running_anything(self):
        with patch("subprocess.run") as run:
            self.assertFalse(spotify.Spotify().control("rm -rf"))
            run.assert_not_called()


class MacroTests(unittest.TestCase):
    def test_builtins_come_first_and_config_is_capped(self):
        m = macros.Macros([{"label": "Tests that are long", "cmd": "true"},
                           {"label": "Two", "cmd": "true"}])
        snap = m.snapshot()
        self.assertEqual([x["l"] for x in snap], ["Terminal", "Lock", "Awake", "Tests that are "])
        self.assertEqual([x.get("ic") for x in snap], ["terminal", "lock", "awake", None])

    def test_bad_index_and_bad_bundle_do_nothing(self):
        m = macros.Macros()
        with patch("subprocess.Popen") as popen:
            self.assertFalse(m.run(9))
            self.assertFalse(m.run(0, "x; rm -rf ~"))
            popen.assert_not_called()

    def test_a_shell_macro_reports_its_result(self):
        for cmd, verdict in (("true", "ok"), ("false", "fail")):
            m = macros.Macros([{"label": "x", "cmd": cmd}])
            self.assertTrue(m.run(3))
            deadline = time.time() + 5
            while time.time() < deadline and m.snapshot()[3]["s"] == "run":
                time.sleep(0.05)
            self.assertEqual(m.snapshot()[3]["s"], verdict)

    def test_awake_toggles_caffeinate_tied_to_the_bridge(self):
        m = macros.Macros()
        with patch("subprocess.Popen") as popen:
            popen.return_value.poll.return_value = None    # still running
            m.run(2)
            args = popen.call_args[0][0]
            self.assertEqual(args[:2], ["/usr/bin/caffeinate", "-di"])
            self.assertIn("-w", args)
            self.assertEqual(m.snapshot()[2]["s"], "on")
            m.run(2)
            popen.return_value.terminate.assert_called_once()
            self.assertEqual(m.snapshot()[2]["s"], "")

    def test_orca_handle_prefers_the_exact_pane(self):
        listing = {"terminals": [{"tabId": "t1", "leafId": "a", "handle": "h-a"},
                                 {"tabId": "t1", "leafId": "b", "handle": "h-b"},
                                 {"tabId": "t2", "leafId": "c", "handle": "h-c"}]}
        self.assertEqual(macros.orca_handle(listing, "t1:b"), "h-b")
        self.assertEqual(macros.orca_handle(listing, "t1:zz"), "h-a")   # same tab
        self.assertIsNone(macros.orca_handle(listing, "t9:a"))


class PermissionTests(unittest.TestCase):
    def setUp(self):
        self.st = server.State.__new__(server.State)
        self.st.lock = threading.Lock()
        self.st.perms, self.st.sessions = {}, {}
        self.st.board_dash_at = time.time()
        self.st.events_seen = 0
        self.payload = {"session_id": "s1", "cwd": "/w/proj", "tool_name": "Bash",
                        "tool_input": {"command": "npm   test"}}

    def ask(self, result):
        t = threading.Thread(target=lambda: result.append(self.st.wait_board(self.payload)))
        t.start()
        for _ in range(100):
            if self.st.perms:
                break
            time.sleep(0.01)
        return t

    def test_tap_approve_returns_allow(self):
        result = []
        t = self.ask(result)
        (pid, e), = self.st.perms.items()
        self.assertEqual((e["tool"], e["what"], e["pj"]), ("Bash", "npm test", "proj"))
        self.assertTrue(self.st.decide(pid, True))
        t.join(2)
        self.assertEqual(result[0]["hookSpecificOutput"]["decision"], {"behavior": "allow"})
        self.assertEqual(self.st.perms, {})

    def test_tap_deny_carries_a_message(self):
        result = []
        t = self.ask(result)
        self.st.decide(next(iter(self.st.perms)), False)
        t.join(2)
        self.assertEqual(result[0]["hookSpecificOutput"]["decision"]["behavior"], "deny")

    def test_no_board_means_no_decision_at_once(self):
        self.st.board_dash_at = 0
        start = time.time()
        self.assertEqual(self.st.wait_board(self.payload), {})
        self.assertLess(time.time() - start, 0.5)

    def test_an_answer_at_the_terminal_releases_the_hook(self):
        result = []
        t = self.ask(result)
        self.st.apply({"session_id": "s1", "hook_event_name": "PostToolUse", "tool_name": "Bash"})
        t.join(2)
        self.assertEqual(result, [{}])

    def test_a_decision_only_counts_once(self):
        result = []
        t = self.ask(result)
        pid = next(iter(self.st.perms))
        self.assertTrue(self.st.decide(pid, True))
        self.assertFalse(self.st.decide(pid, False))
        t.join(2)

    def test_file_paths_are_shown_relative_to_the_project(self):
        self.assertEqual(server._perm_summary("Edit", {"file_path": "/w/proj/src/a.c"}, "/w/proj"),
                         "src/a.c")


class CalendarTests(unittest.TestCase):
    def setUp(self):
        self.st = server.State.__new__(server.State)
        self.st.lock = threading.Lock()

    def test_upcoming_and_in_progress(self):
        now = time.time()
        self.st.set_calendar({"t": "Daily", "start": now + 25 * 60 - 1, "end": now + 3600})
        self.assertEqual(self.st.calendar()["in"], 25)
        self.st.set_calendar({"t": "Daily", "start": now - 60, "end": now + 10 * 60 - 1})
        self.assertEqual(self.st.calendar()["in"], -10)

    def test_finished_is_no_meeting_but_silence_is_off(self):
        now = time.time()
        self.st.set_calendar({"t": "Old", "start": now - 7200, "end": now - 3600})
        self.assertIsNone(self.st.calendar())
        self.st.set_calendar({"t": "X", "start": now + 60, "end": now + 120})
        self.st.cal_at -= 1000
        self.assertEqual(self.st.calendar(), {"err": "off"})
        self.st.cal, self.st.cal_err, self.st.cal_at = None, "", 0.0   # never published
        self.assertEqual(self.st.calendar(), {"err": "off"})

    def test_no_access_is_said_as_such(self):
        self.st.set_calendar({"err": "access"})
        self.assertEqual(self.st.calendar(), {"err": "access"})

    def test_board_text_folds_accents_the_font_cannot_draw(self):
        self.assertEqual(server._board_text("Alinhamento Diário", 39), "Alinhamento Diario")
        self.assertEqual(server._board_text("Ação 🎵", 39), "Acao ?")

    def test_a_meeting_tomorrow_is_labelled(self):
        now = time.time()
        self.st.set_calendar({"t": "Daily", "start": now + 86400, "end": now + 86400 + 900})
        self.assertEqual(self.st.calendar()["w"], "tomorrow")


if __name__ == "__main__":
    unittest.main()
