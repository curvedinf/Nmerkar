#!/bin/sh
# worker_contract.sh — typed worker results and forged action rejection.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8900}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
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
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
login() { curl -s -c "$1" -d user=alice "$BASE/_uruk/login" >/dev/null; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
wait_failed() {
  i=0
  while [ $i -lt 80 ]; do
    S=$(sqlite3 "$DB" 'select state from jobs order by id desc limit 1;')
    [ "$S" = failed ] && { printf '%s' "$S"; return 0; }
    sleep 0.1; i=$((i + 1))
  done
  printf '%s' "$S"
}

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/worker_contract/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
URUK_DB=$DB URUK_PORT=$PORT URUK_POOLS=default:1 "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
login "$T/alice"

check '{"r":"2"}' "a standalone string worker keeps its actual schema" "$(curl -s -b "$T/alice" "$BASE/api/run/string")"
check 500 "a negative worker result is refused by a direct read" "$(code -b "$T/alice" "$BASE/api/run/negative")"
check 500 "an overflowing worker result is refused by a direct read" "$(code -b "$T/alice" "$BASE/api/run/large")"

for kind in string negative large; do
  check 500 "a $kind durable job cannot publish its result" "$(code -b "$T/alice" "$BASE/api/job$kind")"
  check failed "$kind durable job lands failed" "$(wait_failed)"
done
has "the string weave names the required numeric contract" 'expected number' "$(cat "$T/log")"
check '{"r":2}' "a valid bounded worker result still publishes" "$(curl -s -b "$T/alice" "$BASE/api/jobgood")"

PAGE=$(curl -s -b "$T/alice" "$BASE/plain/1")
CSRF=$(csrf_of "$PAGE")
BEFORE=$(sqlite3 "$DB" 'select count(*) from jobs;')
R=$(curl -s -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"draft":5}' -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=/plain/1")
has "a forged numeric draft is rejected before invocation" 'expected str, got int' "$R"
AFTER=$(sqlite3 "$DB" 'select count(*) from jobs;')
check "$BEFORE" "the forged action creates no job" "$AFTER"
stop_server
if [ $fail -eq 0 ]; then echo "worker_contract: all pass"; else echo "worker_contract: $fail FAIL"; exit 1; fi
