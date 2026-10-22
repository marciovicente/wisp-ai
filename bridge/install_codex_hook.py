"""Install Wisp's observer hooks in Codex without changing its existing hooks.

Run with --dry-run to preview, or --remove to undo. After installation Codex
requires review/trust in /hooks. This installer never writes trust records.
"""
from __future__ import annotations

import argparse
import copy
import json
import os
import shlex
import shutil
import sys
import time
from pathlib import Path

SETTINGS = Path(os.environ.get("CODEX_HOME", str(Path.home() / ".codex"))) / "hooks.json"
SOURCE = Path(__file__).resolve().parent / "hook.sh"
DEST = Path.home() / ".wisp" / "codex-hook.sh"
EVENTS = ("SessionStart", "SessionEnd", "UserPromptSubmit", "PreToolUse",
          "PostToolUse", "PermissionRequest", "Stop", "Interrupt",
          "PreCompact", "PostCompact")


def is_ours(handler: dict) -> bool:
    try:
        words = shlex.split(handler.get("command", ""))
    except (ValueError, TypeError):
        return False
    return bool(words) and words[0].endswith("/.wisp/codex-hook.sh")


def configure(original: dict, destination: Path, remove: bool = False) -> dict:
    result = copy.deepcopy(original)
    hooks = result.setdefault("hooks", {})
    if not isinstance(hooks, dict):
        raise ValueError("hooks must be an object")
    # Remove only our handlers, including in groups shared with another tool.
    for event, groups in list(hooks.items()):
        if not isinstance(groups, list):
            raise ValueError(f"{event} must be a list")
        kept = []
        for group in groups:
            if not isinstance(group, dict) or not isinstance(group.get("hooks"), list):
                raise ValueError(f"invalid hook group in {event}")
            handlers = group["hooks"]
            if not all(isinstance(h, dict) for h in handlers):
                raise ValueError(f"invalid handler in {event}")
            others = [h for h in handlers if not is_ours(h)]
            if others == handlers:
                kept.append(group)
            elif others:
                kept.append({**group, "hooks": others})
        if kept:
            hooks[event] = kept
        else:
            hooks.pop(event)
    if not remove:
        for event in EVENTS:
            # Synchronous but bounded to <1s by curl. Background hooks can
            # arrive out of order (a late PreToolUse after Stop means "busy"
            # forever). No stdout or decisions: Wisp only observes.
            hooks.setdefault(event, []).append({"hooks": [{
                "type": "command", "command": shlex.quote(str(destination)) + " codex",
                "timeout": 1}]})
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--remove", action="store_true")
    args = parser.parse_args()
    try:
        if not SETTINGS.exists() and args.remove:
            print("No Codex hooks to remove.")
            return 0
        original = json.loads(SETTINGS.read_text()) if SETTINGS.exists() else {}
        if not isinstance(original, dict):
            raise ValueError("hooks.json must be an object")
        result = configure(original, DEST, args.remove)
        serialized = json.dumps(result, indent=2, ensure_ascii=False) + "\n"
        if args.dry_run:
            print(f"Would {'remove' if args.remove else 'register'} Wisp hooks in {SETTINGS}")
            print(serialized)
            return 0
        if original != result:
            SETTINGS.parent.mkdir(parents=True, exist_ok=True)
            if SETTINGS.exists():
                backup = SETTINGS.with_name(f"hooks.json.bak-wisp-{time.time_ns()}")
                shutil.copy2(SETTINGS, backup)
                print(f"backup: {backup}")
        if not args.remove:
            DEST.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(SOURCE, DEST)
            DEST.chmod(0o755)
        if original != result:
            tmp = SETTINGS.with_name("hooks.json.tmp-wisp")
            tmp.write_text(serialized)
            tmp.replace(SETTINGS)
        if args.remove:
            DEST.unlink(missing_ok=True)
            print("Wisp Codex hooks removed; other hooks preserved.")
        else:
            print(f"Wisp Codex hooks ready: {SETTINGS}")
            print("Review and trust them in Codex /hooks before starting a new session.")
        return 0
    except (OSError, ValueError, TypeError) as exc:
        print(f"Could not configure Codex hooks: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
