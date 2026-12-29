#!/bin/sh
# apply.sh — synchronous `on … apply` in direct and supervised hosts, plus
# the unchanged core list-function apply fallback.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8905}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-apply.XXXXXX")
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
start_server() {
  mode=$1
  if [ "$mode" = direct ]; then
    env -u URUK_DB URUK_POOLS=default:1 URUK_PORT=$PORT "$T/app" >"$T/$mode.log" 2>&1 &
  else
    URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=2 URUK_SUPERVISOR_DEBUG=1 \
      URUK_SUPERVISOR_TIMEOUT_MS=15000 URUK_JOB_WAIT_MS=15000 \
      URUK_POOLS=default:1 URUK_DB="$T/ledger.db" URUK_PORT=$PORT "$T/app" >"$T/$mode.log" 2>&1 &
  fi
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && return 0
    i=$((i + 1)); sleep 0.1
  done
  return 1
}
run_journey() {
  mode=$1
  curl -s -c "$T/$mode.cookie" -d user=alice "$BASE/_uruk/login" >/dev/null
  check '{"r":8}' "$mode synchronous on-apply returns the worker result" "$(curl -s --max-time 20 -b "$T/$mode.cookie" "$BASE/api/apply")"
  check '{"r":6}' "$mode ordinary core apply still works" "$(curl -s --max-time 20 -b "$T/$mode.cookie" "$BASE/api/core")"
  stop_server
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$HERE/tests/apps/apply/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
start_server direct || { echo "direct server did not start"; cat "$T/direct.log"; exit 2; }
run_journey direct
start_server supervised || { echo "supervised server did not start"; cat "$T/supervised.log"; exit 2; }
run_journey supervised
if [ $fail -eq 0 ]; then echo "apply: all pass"; else echo "apply: $fail FAIL"; exit 1; fi
