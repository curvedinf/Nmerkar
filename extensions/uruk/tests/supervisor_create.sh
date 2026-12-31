#!/bin/sh
# supervisor_create.sh — first-write row creation through a supervised action.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8902}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-supervisor-create.XXXXXX")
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
"$NK" --device cpu -c "$HERE/tests/apps/supervisor_create/main.n" "$HERE/tests/apps/supervisor_create/helper.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
setsid sh -c 'echo $$ >"$1"; shift; exec "$@"' sh "$T/server.pid" \
  env URUK_DB="$T/db.sqlite3" URUK_PORT="$PORT" URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=1 "$T/app" >"$T/log" 2>&1 &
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
has "a zero-argument action can create and write a new row" '"ok":true' "$R"
has "the create action commits successfully" '[200]' "$R"
NOTE=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/note/1")
has "the direct write is visible after commit" '"text":"created"' "$NOTE"
has "the helper write is visible after commit" '"other":2' "$NOTE"
has "the cross-TU Boolean write is visible after commit" '"active":true' "$NOTE"
if [ $fail -eq 0 ]; then echo 'supervisor_create: all pass'; else echo "supervisor_create: $fail FAIL"; exit 1; fi
