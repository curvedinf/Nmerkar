#!/bin/sh
# dynamic.sh — direct and saved-Weave dynamic contracts: known inputs succeed,
# while missing dynamic schemas and a mistyped graph input fail closed.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8909}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-dynamic.XXXXXX")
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
      URUK_SUPERVISOR_TIMEOUT_MS=15000 URUK_JOB_WAIT_MS=15000 \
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
  check '{"r":5}' "$mode known direct input succeeds" "$(curl -s --max-time 15 -b "$T/$mode.cookie" "$BASE/api/valid")"
  check '{"r":3}' "$mode known Weave input succeeds" "$(curl -s --max-time 15 -b "$T/$mode.cookie" "$BASE/api/goodinput")"
  check '{"r":42}' "$mode literal Weave input keeps its result schema" "$(curl -s --max-time 15 -b "$T/$mode.cookie" "$BASE/api/identity")"
  check '{"r":7}' "$mode final fn-cell label keeps its result schema" "$(curl -s --max-time 15 -b "$T/$mode.cookie" "$BASE/api/constant/0")"
  before=$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')
  check 500 "$mode used unknown dynamic parameter is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/used/0")"
  check "$before" "used unknown dynamic parameter creates no job" "$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')"
  has "$mode used-parameter schema diagnostic is retained" "dynamic label 'main:lengthify' has no parameter schema" "$(cat "$T/$mode.log")"
  before=$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')
  check 500 "$mode unknown dynamic string input is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/invalid")"
  check "$before" "unknown dynamic string input creates no job" "$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')"
  has "$mode missing parameter schema is retained" "dynamic label 'main:dyn' has no parameter schema" "$(cat "$T/$mode.log")"
  before=$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')
  check 500 "$mode unknown dynamic integer input is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/invalid_str")"
  check "$before" "unknown dynamic integer input creates no job" "$(sqlite3 "$T/ledger.db" 'select count(*) from jobs;')"
  check 500 "$mode mistyped Weave input is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/badinput")"
  check failed "$mode mistyped Weave job lands failed" "$(wait_failed)"
  has "$mode graph type diagnostic is retained" 'expected number' "$(cat "$T/$mode.log")"
  check 500 "$mode unknown Weave input is refused" "$(curl -s --max-time 15 -b "$T/$mode.cookie" -o /dev/null -w '%{http_code}' "$BASE/api/unknownweave")"
  check failed "$mode unknown Weave job lands failed" "$(wait_failed)"
  has "$mode unknown Weave schema diagnostic is retained" "dynamic label 'main:mystery' has no parameter schema" "$(cat "$T/$mode.log")"
  stop_server
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$HERE/tests/apps/dynamic/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
run_mode direct
run_mode supervised
if [ $fail -eq 0 ]; then echo "dynamic: all pass"; else echo "dynamic: $fail FAIL"; exit 1; fi
