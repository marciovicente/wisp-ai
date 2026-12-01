#!/bin/bash
# Forwards Claude Code or Codex hook events to the mascot bridge.
#
# GOLDEN RULE: this runs on the critical path of every tool call. It must never
# delay or block Claude. If the bridge is down it fails in ~200ms and moves on
# in silence — no retries, nothing on stderr.

INPUT=$(cat 2>/dev/null)
ENDPOINT=hook
if [[ "${1:-}" == "codex" ]]; then
  ENDPOINT=hook/codex
fi

# Which app the session runs in (iTerm, Orca, VS Code…): macOS puts the bundle
# id of the terminal in the environment, and the board's "Terminal" button uses
# it to bring that app forward. Reduced to bundle-id characters before it goes
# into a URL.
APP=$(printf '%s' "${__CFBundleIdentifier:-}" | tr -cd 'A-Za-z0-9.-')
# Inside Orca, also which tab:pane the session lives in — Orca's CLI can bring
# that exact terminal forward, not just the app.
PANE=$(printf '%s' "${ORCA_AGENT_PANE:-}" | tr -cd 'A-Za-z0-9:-')

curl -s -X POST \
  -H 'Content-Type: application/json' \
  -d "$INPUT" \
  --connect-timeout 0.2 \
  --max-time 0.6 \
  "http://127.0.0.1:4666/$ENDPOINT?app=$APP&pane=$PANE" >/dev/null 2>&1

# Always 0: a hook that returns an error can interfere with the session.
exit 0
