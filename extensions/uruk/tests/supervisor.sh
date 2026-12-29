#!/bin/sh
# supervisor.sh — per-invocation isolation, deadlines, rollback, and containment.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8901}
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

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
if [ "${ASAN:-0}" = 1 ]; then
  "$NK" --device cpu --emit-c "$REPO/extensions/uruk/tests/apps/supervisor/main.n" -o "$T/app" >"$T/build.log" 2>&1 &&
    cc -O0 -g -w -fsanitize=address -fno-omit-frame-pointer -o "$T/app" "$T/app.c" -lpthread -lm -lsqlite3 >>"$T/build.log" 2>&1 || {
    echo "cannot build (ASAN)"; cat "$T/build.log"; exit 2;
  }
  MEM=0
else
  "$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/supervisor/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
    echo "cannot build"; cat "$T/build.log"; exit 2;
  }
  MEM=134217728
fi
URUK_SUPERVISOR=1 URUK_SUPERVISOR_DEBUG=${ASAN:-0} URUK_SUPERVISOR_MEMORY_BYTES=$MEM URUK_SUPERVISOR_TIMEOUT_MS=3000 URUK_DB=$DB URUK_PORT=$PORT "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
login "$T/alice"
PAGE=$(curl -s -b "$T/alice" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
BEFORE=$(sqlite3 "$DB" 'select count(*) from jobs;')
R=$(curl -s --max-time 5 -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"draft":"must-not-commit"}' -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=/notes/1")
has "a non-terminating action hits the invocation deadline" 'timed out' "$R"
has "the deadline is an HTTP error" '504' "$R"
NOTE=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/note/1")
check '{"text":""}' "the timed-out write is not committed" "$NOTE"
AFTER=$(sqlite3 "$DB" 'select count(*) from jobs;')
check "$BEFORE" "the timed-out staged job is not committed" "$AFTER"
PING=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/ping")
has "the host serves a clean request after the timeout" '"pong":"pong"' "$PING"
SHELL_R=$(curl -s --max-time 5 -b "$T/alice" -w ' [%{http_code}]' "$BASE/api/shell")
has "a shell attempt is contained" '500' "$SHELL_R"
has "the capability denial reaches the parent log" 'cap denied: proc' "$(cat "$T/log")"
PING=$(curl -s --max-time 5 -b "$T/alice" "$BASE/api/ping")
has "the host remains responsive after the denied operation" '"pong":"pong"' "$PING"
if [ "${ASAN:-0}" = 1 ]; then
  if grep -q 'SUMMARY: AddressSanitizer' "$T/log"; then
    bad "the supervisor exits without a sanitizer report" "$(grep -m1 'SUMMARY: AddressSanitizer' "$T/log")"
  else
    ok "the supervisor exits without a sanitizer report"
  fi
fi
stop_server
if [ $fail -eq 0 ]; then echo "supervisor: all pass"; else echo "supervisor: $fail FAIL"; exit 1; fi
