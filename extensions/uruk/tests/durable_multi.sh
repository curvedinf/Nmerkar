#!/bin/sh
# durable_multi.sh — every field of a row commits and survives restart.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8899}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
PROG=
start_server() {
  URUK_DB=$DB URUK_PORT=$PORT "$PROG" >"$T/log" 2>&1 &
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

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/durable_multi/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
PROG=$T/app
start_server || { echo "server did not start"; cat "$T/log"; exit 2; }
login "$T/alice"
PAGE=$(curl -s -b "$T/alice" "$BASE/plain/7")
CSRF=$(csrf_of "$PAGE")
R=$(curl -s -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"__order":["draft","other"],"draft":"first","other":"second","__contract":1}' \
  -w ' [%{http_code}]' "$BASE/_uruk/action/update?__path=/plain/7")
has "the multi-field action commits" '"ok":true' "$R"
NOTE=$(curl -s -b "$T/alice" "$BASE/api/note/7")
check '{"text":"first","other":"second"}' "both fields are visible in memory" "$NOTE"
stop_server
start_server || { echo "server did not restart"; cat "$T/log"; exit 2; }
login "$T/alice2"
NOTE=$(curl -s -b "$T/alice2" "$BASE/api/note/7")
check '{"text":"first","other":"second"}' "both fields survive restart" "$NOTE"
PAYLOAD=$(sqlite3 "$DB" 'select payload from uruk_rows where model='"'"'Note'"'"' and id=7;')
has "the ledger payload contains both fields" '"other":"second"' "$PAYLOAD"
stop_server
if [ $fail -eq 0 ]; then echo "durable_multi: all pass"; else echo "durable_multi: $fail FAIL"; exit 1; fi
