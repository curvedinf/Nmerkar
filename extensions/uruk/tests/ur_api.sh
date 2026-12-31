#!/bin/sh
# ur_api.sh — prefixed point/batch model access, references and worker calls.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8903}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-ur-api.XXXXXX")
cleanup() {
  if [ -f "$T/server.pid" ]; then
    PID=$(cat "$T/server.pid" 2>/dev/null || true)
    if [ -n "$PID" ]; then kill -KILL -"$PID" 2>/dev/null || true; fi
    if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1 || true; fi
  fi
  rm -rf "$T"
}
trap cleanup EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
NKEXTPATH="$REPO/extensions${NKEXTPATH:+:$NKEXTPATH}" "$NK" uruk build "$HERE/tests/apps/ur_api/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
setsid sh -c 'echo $$ >"$1"; shift; exec "$@"' sh "$T/server.pid" \
  env URUK_DB="$T/db.sqlite3" URUK_PORT="$PORT" "$T/app" >"$T/log" 2>&1 &
i=0
while [ $i -lt 100 ]; do
  if curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me"; then break; fi
  i=$((i + 1)); sleep 0.1
done
curl -s -c "$T/alice" -d user=alice "$BASE/_uruk/login" >/dev/null
PAGE=$(curl -s -b "$T/alice" "$BASE/x")
CSRF=$(printf '%s' "$PAGE" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p')
R=$(curl -s --max-time 5 -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{}' -w ' [%{http_code}]' "$BASE/_uruk/action/persist?__path=/x")
has "the supervised bulk action commits" '"ok":true' "$R"
has "the supervised bulk action returns success" '[200]' "$R"
NOTE=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/note")
has "batch reads preserve descriptor order" '{"a":2,"t":"linked","n":5,"c":"linked","u":"Alice"}' "$NOTE"
has "bulk writes and point writes coalesce" '"n":5' "$NOTE"
has "read-your-writes copies the staged value" '"c":"linked"' "$NOTE"
has "the reference link is persisted" '"a":2' "$NOTE"
WORKER=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/worker")
has "urinvoke calls the registered worker" '{"n":4}' "$WORKER"
BAD=$(curl -s -o /dev/null -w '%{http_code}' -b "$T/alice" "$BASE/api/bad")
[ "$BAD" = 400 ] && ok "malformed batch descriptors are refused" || bad "malformed batch descriptors are refused" "got HTTP $BAD"
AFTER=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/worker")
has "the host survives a contained descriptor refusal" '{"n":4}' "$AFTER"
if [ $fail -eq 0 ]; then echo 'ur_api: all pass'; else echo "ur_api: $fail FAIL"; exit 1; fi
