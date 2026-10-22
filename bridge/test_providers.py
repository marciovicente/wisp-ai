"""Multi-provider regression tests. Run: python3 -m unittest discover -s bridge."""
from __future__ import annotations

import contextlib
import io
import json
import os
import tempfile
import threading
import time
import unittest
import urllib.request
from pathlib import Path
from unittest.mock import patch

import codex_limits
import install_codex_hook
import providers
import server


def quotas(pct=31, minutes=300, reset=20000):
    return {"rateLimits": {"primary": {"usedPercent": pct,
            "windowDurationMins": minutes, "resetsAt": reset}, "secondary": None}}


def reading(pct):
    return {"ok": True, "source": "live", "age_s": 10, "bars": [{
        "kind": "weekly", "label": "7d", "pct": pct, "resets_in": "4d",
        "severity": "normal", "active": True, "expired": False}]}


class QuotaTests(unittest.TestCase):
    def test_primary_can_be_weekly_not_five_hours(self):
        result = codex_limits.normalize(codex_limits.quota_data(quotas(minutes=10080)), 100, 100)
        self.assertEqual([b["label"] for b in result["bars"]], ["7d"])
        self.assertEqual(result["peak"], 31)

    def test_null_and_unknown_windows_are_not_zero_percent(self):
        with self.assertRaises(ValueError):
            codex_limits.quota_data({"rateLimits": {"primary": None}})
        data = codex_limits.quota_data(quotas(pct=0, minutes=None, reset=None))
        bar = codex_limits.normalize(data, 100, 100)["bars"][0]
        self.assertEqual(bar["pct"], 0)
        self.assertEqual(bar["label"], "Primary")
        self.assertIsNone(bar["elapsed_pct"])
        self.assertEqual(bar["resets_in"], "—")

    def test_malformed_numbers_and_non_quota_fields_are_not_saved(self):
        for value in [None, "12", True, float("nan"), float("inf"), -1, 101]:
            with self.subTest(value=value), self.assertRaises(ValueError):
                codex_limits.quota_data(quotas(pct=value))
        raw = quotas()
        raw["unrelated_secret"] = "not-a-real-token"
        self.assertNotIn("not-a-real-token", json.dumps(codex_limits.quota_data(raw)))

    def test_multiple_buckets_and_expiry(self):
        raw = {"rateLimitsByLimitId": {
            "codex": quotas(75)["rateLimits"],
            "other": quotas(99, reset=90)["rateLimits"]}}
        result = codex_limits.normalize(codex_limits.quota_data(raw), 80, 100)
        self.assertEqual(len(result["bars"]), 2)
        self.assertEqual(result["peak"], 75)
        expired = result["bars"][1]
        self.assertTrue(expired["expired"])
        self.assertIsNone(expired["elapsed_pct"])

    def test_pace_is_frozen_at_fetch_time(self):
        data = codex_limits.quota_data(quotas(minutes=60, reset=3700))
        first = codex_limits.normalize(data, 100, 100)["bars"][0]
        later = codex_limits.normalize(data, 100, 1900)["bars"][0]
        self.assertEqual(first["elapsed_pct"], 0)
        self.assertEqual(first["elapsed_pct"], later["elapsed_pct"])
        expired = codex_limits.normalize(data, 100, 3700)
        self.assertEqual(expired["peak"], -1)
        self.assertIsNone(expired["bars"][0]["elapsed_pct"])

    def test_error_keeps_reading_age_and_backoff_across_restart(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "limits.json"
            collector = codex_limits.Collector(path)
            data = codex_limits.quota_data(quotas(reset=time.time() + 3600))
            with patch.object(codex_limits, "find_binary", return_value="codex"), \
                 patch.object(codex_limits, "fetch", return_value=data):
                collector.refresh()
            fetched = collector.fetched_at
            with patch.object(codex_limits, "find_binary", return_value="codex"), \
                 patch.object(codex_limits, "fetch", side_effect=TimeoutError("timed out")):
                collector.refresh()
            self.assertEqual(collector.fetched_at, fetched)
            self.assertEqual(collector.snapshot()["peak"], 31)
            self.assertIn("timed out", collector.snapshot()["error"])
            restored = codex_limits.Collector(path)
            self.assertEqual(restored.fetched_at, fetched)
            self.assertEqual(restored.next_attempt, collector.next_attempt)
            self.assertEqual(restored.backoff, 600)

    def test_bad_cache_does_not_break_startup(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "limits.json"
            for raw in ("[", "[]", '{"payload": {"rateLimits": null}}'):
                path.write_text(raw)
                self.assertFalse(codex_limits.Collector(path).snapshot()["ok"])

    def test_rpc_handshake_and_child_cleanup(self):
        with tempfile.TemporaryDirectory() as folder:
            fake = Path(folder) / "codex"
            pidfile = Path(folder) / "pid"
            log = Path(folder) / "requests"
            fake.write_text("#!/usr/bin/python3\n" + f'''
import json, os, sys, time
from pathlib import Path
Path({str(pidfile)!r}).write_text(str(os.getpid()))
for line in sys.stdin:
    msg = json.loads(line)
    with open({str(log)!r}, 'a') as f:
        f.write(msg['method'] + '\\n')
    if msg['method'] == 'initialize':
        print(json.dumps({{'id': 1, 'result': {{}}}}), flush=True)
    elif msg['method'] == 'account/rateLimits/read':
        print(json.dumps({{'id': 2, 'result': {quotas()!r}}}), flush=True)
''')
            fake.chmod(0o755)
            self.assertIn("rateLimitsByLimitId", codex_limits.fetch(str(fake)))
            self.assertEqual(log.read_text().splitlines(),
                             ["initialize", "initialized", "account/rateLimits/read"])
            with self.assertRaises(ProcessLookupError):
                os.kill(int(pidfile.read_text()), 0)
            fake.write_text("#!/usr/bin/python3\nimport time\ntime.sleep(30)\n")
            before = time.monotonic()
            with self.assertRaises(TimeoutError):
                codex_limits.fetch(str(fake), timeout=.1)
            self.assertLess(time.monotonic() - before, 2)


class BoardPagesTests(unittest.TestCase):
    def test_model_scoped_claude_limits_have_distinct_ids(self):
        data = reading(20)
        data["bars"][0]["kind"] = "weekly_scoped"
        data["bars"][0]["label"] = "Weekly Opus"
        data["bars"].append({**data["bars"][0], "label": "Weekly Sonnet"})
        bars = providers.pack("claude", data)["limits"]
        self.assertNotEqual(bars[0]["id"], bars[1]["id"])

    def groups(self, minutes=10080):
        claude = reading(43)
        claude["bars"][0].update(kind="weekly_all", label="Weekly")
        claude["bars"] += [{**claude["bars"][0], "kind": "session", "label": "5h", "pct": 14},
                            {**claude["bars"][0], "kind": "weekly_scoped", "label": "Weekly Fable", "pct": 0}]
        codex = codex_limits.normalize(codex_limits.quota_data(quotas(6, minutes)), 10000, now=10010)
        return [providers.pack("claude", claude), providers.pack("codex", codex)]

    def test_main_has_both_providers_and_fable_is_extra(self):
        pages = providers.board_pages(self.groups())
        self.assertEqual([b["l"] for b in pages["lim"]],
                         ["Claude Weekly", "Claude 5h", "Codex Weekly"])
        self.assertEqual([b["p"] for b in pages["lim"]], [43, 14, 6])
        self.assertEqual(pages["lim_extra"][0]["l"], "Claude Weekly Fable")
        self.assertEqual(pages["lim"][2]["pr"], "codex")

    def test_codex_weekly_is_based_on_duration_and_other_windows_are_extra(self):
        groups = self.groups(300)
        self.assertEqual([b["l"] for b in providers.board_pages(groups)["lim_extra"]],
                         ["Claude Weekly Fable", "Codex 5h"])
        payload = codex_limits.quota_data(quotas(12, 300))
        payload["rateLimitsByLimitId"]["codex"]["secondary"] = {
            "usedPercent": 6, "windowDurationMins": 10080, "resetsAt": 20000}
        groups[1] = providers.pack("codex", codex_limits.normalize(payload, 10000, now=10010))
        pages = providers.board_pages(groups)
        self.assertEqual(pages["lim"][-1]["l"], "Codex Weekly")
        self.assertEqual(pages["lim_extra"][-1]["l"], "Codex 5h")

    def test_page_age_uses_oldest_provider_and_unknown_is_not_fresh(self):
        groups = self.groups()
        groups[1]["age_s"] = 1200
        pages = providers.board_pages(groups)
        self.assertEqual(pages["lim_age"], 1200)
        self.assertEqual(pages["lim_extra_age"], 10)
        groups[1]["age_s"] = -1
        self.assertEqual(providers.board_pages(groups)["lim_age"], -1)

    def test_codex_only_and_nonstandard_plans_still_display(self):
        for minutes in (10080, 300, None):
            groups = self.groups(minutes)
            pages = providers.board_pages(groups[1:])
            self.assertEqual(len(pages["lim"]), 1)
            self.assertEqual(pages["lim"][0]["pr"], "codex")
            self.assertEqual(pages["lim_extra"], [])


class StateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        with patch.object(server.limits, "load_live", return_value=(None, 0)):
            self.state = server.State()
        self.state.codex = codex_limits.Collector(Path(self.temp.name) / "cache.json")
        self.groups = BoardPagesTests().groups()
        self.groups[0]["limits"][0]["p"] = 45
        self.groups[1]["limits"][0]["p"] = 12

    def event(self, event, provider="codex", sid="one", **extra):
        self.state.apply({"session_id": sid, "hook_event_name": event, **extra}, provider)

    def test_same_session_id_across_providers_and_model_shapes(self):
        self.event("UserPromptSubmit", model="codex-model")
        self.event("UserPromptSubmit", provider="claude", model={"id": "claude-model"})
        self.assertEqual(len(self.state.sessions), 2)
        self.assertEqual(self.state.sessions["codex:one"]["model"], "codex-model")
        self.assertEqual(self.state.sessions["claude:one"]["model"], "claude-model")
        self.event("SessionEnd")
        self.assertEqual(list(self.state.sessions), ["claude:one"])

    def test_questions_permissions_interrupt_and_parallel_tools(self):
        self.event("PreToolUse", tool_name="Bash", tool_use_id="a")
        self.event("PreToolUse", tool_name="request_user_input", tool_use_id="b",
                   tool_input={"questions": [{"header": "Database"}]})
        self.assertEqual(self.state.sessions["codex:one"]["status"], "asking")
        self.event("PostToolUse", tool_use_id="a")
        self.assertEqual(self.state.sessions["codex:one"]["status"], "asking")
        self.event("PostToolUse", tool_use_id="b")
        self.assertEqual(self.state.sessions["codex:one"]["status"], "working")
        self.event("PermissionRequest", tool_name="Bash")
        self.assertEqual(self.state.sessions["codex:one"]["status"], "waiting")
        self.event("Interrupt")
        self.assertEqual(self.state.sessions["codex:one"]["status"], "idle")

    def test_codex_completion_does_not_trigger_anthropic_fetch(self):
        self.event("Stop")
        self.assertEqual(self.state.tasks_done, 0)
        self.event("Stop", provider="claude")
        self.assertEqual(self.state.tasks_done, 1)

    def test_compaction_does_not_reset_busy_to_idle(self):
        self.event("PreCompact")
        self.event("SessionStart", source="compact")
        self.assertEqual(self.state.sessions["codex:one"]["status"], "working")

    def test_main_limits_stay_put_across_time_and_session_activity(self):
        first = self.state.snapshot(self.groups)
        self.event("UserPromptSubmit")
        for n in range(4):
            self.event("UserPromptSubmit", provider="claude", sid=str(n))
        with patch.object(server.time, "monotonic", return_value=300):
            second = self.state.snapshot(self.groups)
        self.assertEqual(len(second["s"]), 4)
        self.assertEqual(first["lim"], second["lim"])
        self.assertEqual(second["lim"][2]["l"], "Codex Weekly")

    def test_expired_windows_never_go_to_firmware(self):
        for group in self.groups:
            for bar in group["limits"]:
                bar["x"] = True
        result = self.state.snapshot(self.groups)
        self.assertEqual(result["lim"], [])
        self.assertEqual(result["lim_extra"], [])
        self.assertEqual(result["lim_age"], -1)

    def test_board_payload_fits_4096_byte_buffer_with_two_full_pages(self):
        for n in range(4):
            self.event("PreToolUse", sid=str(n) + "a" * 35, tool_name="測" * 40,
                       cwd="/" + "項" * 30, model="型" * 30)
        self.groups[1]["limits"] = [
            {**self.groups[1]["limits"][0], "id": "x" * 150,
             "l": "窗口" * 30, "s": "critical"} for _ in range(8)]
        with patch.object(server.WEATHER, "read", return_value={
                "t": 25, "hi": 30, "lo": 20, "c": "thunderstorm", "i": "storm"}):
            result = self.state.snapshot(self.groups)
        encoded = json.dumps(result, separators=(",", ":"), ensure_ascii=False).encode()
        self.assertLess(len(encoded), 4096)
        self.assertEqual(len(result["lim"]), 4)
        self.assertEqual(len(result["lim_extra"]), 4)
        self.assertNotIn("id", result["s"][0])
        self.assertLessEqual(len(result["s"][0]["dt"].encode()), 39)
        for bar in result["lim"] + result["lim_extra"]:
            self.assertLessEqual(len(bar["l"].encode()), 23)

    def test_malformed_and_unknown_events_do_not_create_sessions(self):
        for payload in ([], {}, {"session_id": "one", "hook_event_name": []},
                        {"session_id": "one", "hook_event_name": "unknown"}):
            self.state.apply(payload)
        self.assertFalse(self.state.sessions)

    def test_http_routes_and_legacy_claude_contract(self):
        with patch.object(server, "STATE", self.state), \
             patch.object(self.state, "provider_limits", return_value=self.groups), \
             patch.object(server.config, "read", return_value={"require_token": True}):
            http = server.ThreadingHTTPServer(("127.0.0.1", 0), server.Handler)
            worker = threading.Thread(target=http.serve_forever, daemon=True)
            worker.start()
            base = f"http://127.0.0.1:{http.server_port}"
            try:
                for route in ("/hook", "/hook/codex"):
                    raw = json.dumps({"session_id": "shared", "hook_event_name": "UserPromptSubmit"}).encode()
                    with urllib.request.urlopen(base + route, raw, timeout=2) as response:
                        self.assertEqual(response.status, 200)
                with urllib.request.urlopen(base + "/app", timeout=2) as response:
                    app = json.load(response)
                self.assertEqual(len(app["sessions"]), 2)
                self.assertEqual({s["pr"] for s in app["sessions"]}, {"claude", "codex"})
                self.assertEqual(app["limits"][0]["p"], 45)
                self.assertEqual(app["providers"][1]["limits"][0]["p"], 12)
            finally:
                http.shutdown()
                http.server_close()
                worker.join()


class InstallerTests(unittest.TestCase):
    def test_idempotent_install_and_surgical_removal(self):
        destination = Path("/tmp/user with spaces/.wisp/codex-hook.sh")
        other = {"type": "command", "command": "echo keep-me"}
        original = {"description": "keep", "hooks": {"Stop": [{"hooks": [other]}]}}
        installed = install_codex_hook.configure(original, destination)
        self.assertEqual(installed, install_codex_hook.configure(installed, destination))
        mine = installed["hooks"]["Stop"].pop()["hooks"][0]
        installed["hooks"]["Stop"][0]["hooks"].append(mine)
        self.assertEqual(original, install_codex_hook.configure(installed, destination, remove=True))

    def test_dry_run_does_not_write_and_real_install_backs_up(self):
        with tempfile.TemporaryDirectory() as folder:
            settings = Path(folder) / "codex/hooks.json"
            dest = Path(folder) / ".wisp/codex-hook.sh"
            with patch.object(install_codex_hook, "SETTINGS", settings), \
                 patch.object(install_codex_hook, "DEST", dest), \
                 contextlib.redirect_stdout(io.StringIO()):
                with patch("sys.argv", ["installer", "--dry-run"]):
                    self.assertEqual(install_codex_hook.main(), 0)
                self.assertFalse(settings.exists())
                self.assertFalse(dest.exists())
                settings.parent.mkdir()
                settings.write_text('{"description":"existing"}')
                with patch("sys.argv", ["installer"]):
                    self.assertEqual(install_codex_hook.main(), 0)
                self.assertEqual(len(list(settings.parent.glob("*.bak-wisp-*"))), 1)
                self.assertTrue(os.access(dest, os.X_OK))
                with patch("sys.argv", ["installer", "--remove"]):
                    self.assertEqual(install_codex_hook.main(), 0)
                self.assertFalse(dest.exists())
                self.assertEqual(json.loads(settings.read_text())["description"], "existing")


if __name__ == "__main__":
    unittest.main()
