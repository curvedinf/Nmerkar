#!/bin/sh
# browser.sh — the notes page in a real headless Chrome: serve the example
# on a private port and let tests/browser.mjs drive it.
#
#   sh extensions/uruk/tests/browser.sh [path-to-nk]      (CHROME=<binary>)
#
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8789}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
SRV=
# `nk prog.n` runs the compiled program as a child: stop that child first,
# then nk. (In ASAN=1 mode the program itself is $SRV and has no child.)
stop_server() {
  [ -n "$SRV" ] || return 0
  pkill -TERM -P "$SRV" 2>/dev/null
  kill -TERM "$SRV" 2>/dev/null
}
trap 'stop_server; rm -rf "$T"' EXIT
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
echo "browser.sh: $BASE"
URUK_PORT=$PORT "$NK" --device cpu "$HERE/examples/notes/main.n" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 300 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
node "$HERE/tests/browser.mjs" "$BASE"
rc=$?
stop_server
wait $SRV 2>/dev/null
SRV=
if grep -q 'signal 11\|Segmentation\|failed in the host' "$T/log"; then
  echo "  FAIL  server log"; exit 1
fi
exit $rc
