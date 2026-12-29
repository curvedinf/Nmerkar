#!/bin/sh
# durable.sh — durable model rows, restart reload, and atomic rollback.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8897}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
PROG=
start_server() {
  URUK_DB=$DB URUK_PORT=$PORT URUK_POOLS=default:2 "$PROG" >"$T/log" 2>&1 &
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && return 0
    i=$((i + 1)); sleep 0.1
  done
  return 1
}
stop_server() {
  [ -n "$SRV" ] || return 0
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
login() { curl -s -c "$1" -d user=alice "$BASE/_uruk/login" >/dev/null; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
act() {
  curl -s -b "$1" -H "X-Uruk-CSRF: $2" -H 'Content-Type: application/json' \
    -d "$3" -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=$4"
}
wait_counted() {
  i=0
  while [ $i -lt 60 ]; do
    V=$(curl -s -b "$T/alice" "$BASE/api/counted" | sed -n 's/{"counted":\([0-9]*\)}/\1/p')
    [ "$V" != 0 ] && { printf '%s' "$V"; return 0; }
    sleep 0.1; i=$((i + 1))
  done
  printf '%s' "$V"
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/weave/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
PROG=$T/app
start_server || { echo "server did not start"; cat "$T/log"; exit 2; }
login "$T/alice"
PAGE=$(curl -s -b "$T/alice" "$BASE/plain/1")
CSRF=$(csrf_of "$PAGE")
R=$(act "$T/alice" "$CSRF" '{"draft":"durable","__contract":1}' /plain/1)
has "the initial durable save commits" '"ok":true' "$R"
COUNT=$(wait_counted)
check 1 "the staged job runs before restart" "$COUNT"
stop_server

start_server || { echo "server did not restart"; cat "$T/log"; exit 2; }
login "$T/alice2"
NOTE=$(curl -s -b "$T/alice2" "$BASE/api/note/1")
check '{"text":"durable"}' "the model row survives restart" "$NOTE"
JOB=$(curl -s -b "$T/alice2" "$BASE/_uruk/jobs/1")
has "the staged job survives restart as done" '"state":"done"' "$JOB"

sqlite3 "$DB" "CREATE TRIGGER fail_row_insert BEFORE INSERT ON uruk_rows BEGIN SELECT RAISE(ABORT, 'forced persistence failure'); END;"
login "$T/alice3"
PAGE=$(curl -s -b "$T/alice3" "$BASE/plain/99")
CSRF=$(csrf_of "$PAGE")
R=$(act "$T/alice3" "$CSRF" '{"draft":"bad","__contract":1}' /plain/99)
has "a persistence failure refuses the action" '500' "$R"
NOTE=$(curl -s -b "$T/alice3" "$BASE/api/note/99")
check '{"text":""}' "the failed row is rolled back" "$NOTE"
JOBS=$(sqlite3 "$DB" 'select count(*) from jobs;')
check 1 "the failed action leaves no staged job" "$JOBS"
NOTE=$(curl -s -b "$T/alice3" "$BASE/api/note/1")
check '{"text":"durable"}' "the earlier committed row is preserved" "$NOTE"
sqlite3 "$DB" 'DROP TRIGGER fail_row_insert;'
stop_server
if [ $fail -eq 0 ]; then echo "durable: all pass"; else echo "durable: $fail FAIL"; exit 1; fi
