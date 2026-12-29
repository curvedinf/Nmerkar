#!/bin/sh
# labels.sh — template calls into application labels through the compiler's
# build-plan label table. The fixture's isClear label is only referenced by
# markup, not by an executing instruction.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8895}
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
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "no '$2' in: $3" ;; esac; }
lacks() { case "$3" in *"$2"*) bad "$1" "found '$2' in: $3" ;; *) ok "$1" ;; esac; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/comp/tests/urukplan/good.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
URUK_PORT=$PORT "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
curl -s -c "$T/cookies" -d user=alice "$BASE/_uruk/login" >/dev/null
PAGE=$(curl -s -b "$T/cookies" "$BASE/notes/1")
STATUS=$(curl -s -o /dev/null -w '%{http_code}' -b "$T/cookies" "$BASE/notes/1")
if [ "$STATUS" = 200 ]; then ok "the helper-calling page answers 200"; else bad "the helper-calling page answers 200" "got $STATUS"; fi
has "the application label renders its result" 'full' "$PAGE"
lacks "the label is not reported as unknown" 'unknown function' "$PAGE"
if grep -q 'unknown function\|failed in the host' "$T/log"; then
  bad "the server log is clean" "$(grep -m1 'unknown function\|failed in the host' "$T/log")"
else
  ok "the server log is clean"
fi
if [ $fail -eq 0 ]; then echo "labels: all pass"; else echo "labels: $fail FAIL"; exit 1; fi
