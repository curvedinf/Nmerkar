#!/bin/sh
# memory.sh — an invocation that exceeds its address-space budget cannot
# commit its staged write, and the trusted host remains usable.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8906}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-memory.XXXXXX")
SRV=
stop_server() {
  [ -n "$SRV" ] || return 0
  pkill -TERM -P "$SRV" 2>/dev/null
  kill -TERM "$SRV" 2>/dev/null
  wait "$SRV" 2>/dev/null
  SRV=
}
trap 'stop_server; rm -rf "$T"' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$HERE/tests/apps/supervisor/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=2 URUK_SUPERVISOR_DEBUG=1 \
  URUK_SUPERVISOR_MEMORY_BYTES=16777216 URUK_SUPERVISOR_TIMEOUT_MS=3000 \
  URUK_DB="$T/ledger.db" URUK_PORT=$PORT "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
curl -s -c "$T/alice" -d user=alice "$BASE/_uruk/login" >/dev/null
PAGE=$(curl -s -b "$T/alice" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
STATUS=$(curl -s --max-time 10 -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" \
  -H 'Content-Type: application/json' -d '{"draft":"memory"}' \
  -o "$T/response" -w '%{http_code}' "$BASE/_uruk/action/grow?__path=/notes/1")
if [ "$STATUS" = 500 ] || [ "$STATUS" = 504 ]; then
  ok "an over-budget invocation is refused"
else
  bad "an over-budget invocation is refused" "got HTTP $STATUS: $(cat "$T/response")"
fi
check '{"text":""}' "the staged write is rolled back" "$(curl -s -b "$T/alice" "$BASE/api/note/1")"
has "the host serves a clean request after the memory failure" '"pong":"pong"' "$(curl -s -b "$T/alice" "$BASE/api/ping")"
if [ $fail -eq 0 ]; then echo "memory: all pass"; else echo "memory: $fail FAIL"; exit 1; fi
