#!/bin/sh
# grants.sh — per-action job grants: a normal action commits, while a
# test-only forged staged job is rejected before it reaches the ledger.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8908}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-grants.XXXXXX")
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
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
run_case() {
  mode=$1; bin=$2; want=$3
  rm -f "$T/$mode.db" "$T/$mode.db-wal" "$T/$mode.db-shm"
  URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=2 URUK_SUPERVISOR_DEBUG=1 \
    URUK_DB="$T/$mode.db" URUK_PORT=$PORT "$bin" >"$T/$mode.log" 2>&1 &
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
    i=$((i + 1)); sleep 0.1
  done
  curl -s -c "$T/$mode.cookie" -d user=alice "$BASE/_uruk/login" >/dev/null
  PAGE=$(curl -s -b "$T/$mode.cookie" "$BASE/t/1")
  CSRF=$(csrf_of "$PAGE")
  STATUS=$(curl -s --max-time 15 -b "$T/$mode.cookie" -H "X-Uruk-CSRF: $CSRF" \
    -H 'Content-Type: application/json' \
    -d '{"name":"Ann","n":3,"price":2.5,"ok":true,"__order":["name","n","price","ok"]}' \
    -o "$T/$mode.response" -w '%{http_code}' "$BASE/_uruk/action/saveItem?__path=/t/1")
  check "$want" "$mode action status" "$STATUS"
  check 0 "$mode leaves no staged job in the ledger" "$(sqlite3 "$T/$mode.db" 'select count(*) from jobs;')"
  stop_server
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu --emit-c "$HERE/tests/apps/template/main.n" -o "$T/app" >"$T/emit.log" 2>&1 || {
  echo "cannot emit"; cat "$T/emit.log"; exit 2;
}
cc -w -o "$T/normal" "$T/app.c" -lpthread -lm -lsqlite3 || { echo "cannot build normal"; exit 2; }
cc -DURUK_TEST_FORGE_JOB=1 -w -o "$T/forged" "$T/app.c" -lpthread -lm -lsqlite3 || { echo "cannot build forged"; exit 2; }
run_case normal "$T/normal" 200
run_case forged "$T/forged" 403
if [ $fail -eq 0 ]; then echo "grants: all pass"; else echo "grants: $fail FAIL"; exit 1; fi
