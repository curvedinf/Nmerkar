#!/bin/sh
# background.sh — trusted detached workers, delayed continuation and model commits.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8904}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-background.XXXXXX")
cleanup() {
  if [ -f "$T/server.pid" ]; then
    PID=$(cat "$T/server.pid" 2>/dev/null || true)
    if [ -n "$PID" ]; then kill -KILL -"$PID" 2>/dev/null || true; fi
    if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1 || true; fi
  fi
  rm -rf "$T"
}
trap cleanup EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
NKEXTPATH="$REPO/extensions${NKEXTPATH:+:$NKEXTPATH}" "$NK" uruk build "$HERE/tests/apps/background/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
setsid sh -c 'echo $$ >"$1"; shift; exec "$@"' sh "$T/server.pid" \
  env URUK_DB="$T/db.sqlite3" URUK_PORT="$PORT" URUK_POOLS=pipeline:1,default:1 URUK_TRUSTED_POOLS=pipeline "$T/app" >"$T/log" 2>&1 &
i=0
while [ $i -lt 100 ]; do
  if curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me"; then break; fi
  i=$((i + 1)); sleep 0.1
done
curl -s -c "$T/alice" -d user=alice "$BASE/_uruk/login" >/dev/null
PAGE=$(curl -s -b "$T/alice" "$BASE/x")
CSRF=$(printf '%s' "$PAGE" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p')
R=$(curl -s --max-time 5 -b "$T/alice" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{}' -w ' [%{http_code}]' "$BASE/_uruk/action/start?__path=/x")
has "background submission returns successfully" '[200]' "$R"
NOTE=
i=0
while [ $i -lt 50 ]; do
  NOTE=$(curl -s --max-time 2 -b "$T/alice" "$BASE/api/note")
  case "$NOTE" in *background*) break;; esac
  i=$((i + 1)); sleep 0.1
done
has "the later trusted-pool attempt commits the model write" '"text":"background"' "$NOTE"
JOB=$(curl -s --max-time 5 -b "$T/alice" "$BASE/_uruk/jobs/1")
has "the first attempt records a deferred continuation" 'deferred' "$JOB"
has "the deferred job eventually completes" '"state":"done"' "$JOB"
if [ $fail -eq 0 ]; then echo 'background: all pass'; else echo "background: $fail FAIL"; cat "$T/log"; exit 1; fi
