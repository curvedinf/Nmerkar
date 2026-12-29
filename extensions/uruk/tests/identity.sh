#!/bin/sh
# identity.sh — untrusted deployments fail closed when a separate OS identity
# cannot be established.  The root-only successful setuid path is environment
# dependent and is not claimed by this gate.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8904}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-identity.XXXXXX")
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

if [ "$(id -u)" -eq 0 ]; then
  echo "  --    unprivileged refusal checks unverified (running as root; the setuid path needs a separate integration environment)"
  exit 1
fi
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$HERE/tests/apps/supervisor/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=2 URUK_SUPERVISOR_UNTRUSTED=1 URUK_SUPERVISOR_DEBUG=1 \
  URUK_DB="$T/ledger.db" URUK_PORT=$PORT "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
curl -s -c "$T/alice" -d user=alice "$BASE/_uruk/login" >/dev/null
STATUS=$(curl -s -b "$T/alice" -o "$T/response" -w '%{http_code}' "$BASE/api/ping")
check 500 "an untrusted invocation without a separate identity is refused" "$STATUS"
check 200 "the trusted host remains responsive after the refusal" "$(curl -s -b "$T/alice" -o /dev/null -w '%{http_code}' "$BASE/_uruk/me")"
STATUS=$(curl -s -b "$T/alice" -o /dev/null -w '%{http_code}' "$BASE/api/ping")
check 500 "a later invocation fails closed rather than dropping isolation" "$STATUS"
if [ $fail -eq 0 ]; then echo "identity: all pass"; else echo "identity: $fail FAIL"; exit 1; fi
