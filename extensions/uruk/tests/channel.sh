#!/bin/sh
# channel.sh — a worker cannot turn a well-shaped write message into a model
# commit, in either the trusted or supervised host.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8907}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-channel.XXXXXX")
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
wait_failed() {
  i=0
  while [ $i -lt 100 ]; do
    state=$(sqlite3 "$T/ledger.db" 'select state from jobs order by id desc limit 1;')
    [ "$state" = failed ] && { printf '%s' "$state"; return 0; }
    sleep 0.1; i=$((i + 1))
  done
  printf '%s' "$state"
}
run_mode() {
  mode=$1
  rm -f "$T/ledger.db" "$T/ledger.db-wal" "$T/ledger.db-shm"
  if [ "$mode" = supervised ]; then
    URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=2 URUK_SUPERVISOR_DEBUG=1 \
      URUK_POOLS=default:1 URUK_DB="$T/ledger.db" URUK_PORT=$PORT "$T/app" >"$T/$mode.log" 2>&1 &
  else
    URUK_POOLS=default:1 URUK_DB="$T/ledger.db" URUK_PORT=$PORT "$T/app" >"$T/$mode.log" 2>&1 &
  fi
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
    i=$((i + 1)); sleep 0.1
  done
  curl -s -c "$T/$mode.cookie" -d user=alice "$BASE/_uruk/login" >/dev/null
  check 500 "$mode worker write is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/write")"
  check failed "$mode invalid worker lands failed" "$(wait_failed)"
  check '{"text":""}' "$mode forged write does not commit" "$(curl -s -b "$T/$mode.cookie" "$BASE/api/note/1")"
  check '{"pong":"pong"}' "$mode host remains responsive" "$(curl -s -b "$T/$mode.cookie" "$BASE/api/ping")"
  stop_server
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$HERE/tests/apps/channel/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
run_mode direct
run_mode supervised
if [ $fail -eq 0 ]; then echo "channel: all pass"; else echo "channel: $fail FAIL"; exit 1; fi
