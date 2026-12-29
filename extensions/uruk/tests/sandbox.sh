#!/bin/sh
# sandbox.sh — pure Uruk builds and runtime capability-ceiling enforcement.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8898}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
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

if "$NK" uruk build "$REPO/extensions/uruk/tests/apps/sandbox/main.n" -o "$T/pure" >"$T/pure.out" 2>"$T/pure.err"; then
  bad "pure build rejects shell" "compiler accepted a proc operation"
elif grep -q 'proc.*denied' "$T/pure.err"; then
  ok "pure build rejects shell at compile time"
else
  bad "pure build diagnostic" "$(cat "$T/pure.err")"
fi

"$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/sandbox/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build runtime fixture"; cat "$T/build.log"; exit 2;
}
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
NK_CAP_CEILING='' URUK_PORT=$PORT "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
STATUS=$(curl -s -o "$T/response" -w '%{http_code}' "$BASE/")
if [ "$STATUS" = 500 ]; then ok "runtime ceiling contains the denied operation"; else bad "runtime ceiling status" "got $STATUS"; fi
has "runtime ceiling names the denied capability" 'cap denied: proc' "$(cat "$T/log")"
stop_server
if [ $fail -eq 0 ]; then echo "sandbox: all pass"; else echo "sandbox: $fail FAIL"; exit 1; fi
