#!/bin/sh
# contract.sh — runtime contract version and argument-tag validation.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8896}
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
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/extensions/uruk/examples/notes/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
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
CSRF=$(printf '%s' "$PAGE" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p')
post() {
  curl -s -b "$T/cookies" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
    -d "$1" -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=/notes/1"
}
R=$(post '{"__args":[1],"__contract":1}')
has "a versioned numeric draft is rejected by the action contract" "expects str, got int" "$R"
R=$(post '{"__args":["ok"],"__contract":999}')
has "an incompatible contract version is rejected" "unsupported Uruk contract version" "$R"
R=$(post '{"__args":["ok"],"__contract":1}')
has "a valid versioned save commits" '"ok":true' "$R"
if [ $fail -eq 0 ]; then echo "contract: all pass"; else echo "contract: $fail FAIL"; exit 1; fi
