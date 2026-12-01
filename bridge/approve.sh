#!/bin/bash
# Lets the Wisp board answer a Claude Code permission prompt.
#
# Registered for PermissionRequest only, and NOT async — unlike hook.sh, this
# one has to wait, because its stdout is the answer. The bridge holds the
# request until someone taps Approve or Deny on the board, and prints the JSON
# decision Claude Code expects. With no board connected, or no tap within the
# configured wait (approve_wait_s in ~/.wisp/config.json), it prints nothing —
# and printing nothing means "no decision": the normal prompt goes on as usual.
#
# Fails closed to the normal prompt, never to an approval: bridge down -> curl
# gives up in 200ms; HTTP error -> -f swallows the body; exit is always 0.

INPUT=$(cat 2>/dev/null)

curl -s -f -X POST \
  -H 'Content-Type: application/json' \
  -d "$INPUT" \
  --connect-timeout 0.2 \
  --max-time 300 \
  "http://127.0.0.1:4666/perm" 2>/dev/null

exit 0
