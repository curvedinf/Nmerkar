#!/bin/sh
# revocation.sh — acceptance row 7: revoke access during a job.
# A page stream opened while the owner could read the note must stop when the
# owner is transferred; fresh page and stream requests for the former owner
# are refused. The job itself may finish, but its result is not published to
# the revoked viewer.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8892}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
SSE=
stop_server() {
  [ -n "$SSE" ] && { kill "$SSE" 2>/dev/null; wait "$SSE" 2>/dev/null; SSE=; }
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
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $(printf '%s' "$3" | cut -c1-160)" ;; esac; }
lacks() { case "$3" in *"$2"*) bad "$1" "found '$2'" ;; *) ok "$1" ;; esac; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
stream_code() { curl -s -o /dev/null --max-time 1 -w '%{http_code}' "$@"; }
get() { curl -s "$@"; }
login() { curl -s -o /dev/null -c "$1" -d "user=$2" "$BASE/_uruk/login"; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
jobid_of() { printf '%s' "$1" | sed -n 's/.*"job":\([0-9]*\).*/\1/p' | head -1; }
state_of() { get -b "$A" "$BASE/_uruk/jobs/$1" | sed -n 's/.*"state":"\([a-z]*\)".*/\1/p'; }
wait_state() { # id, want
  i=0
  while [ $i -lt 80 ]; do
    S=$(state_of "$1")
    [ "$S" = "$2" ] && { printf '%s' "$S"; return 0; }
    sleep 0.1; i=$((i + 1))
  done
  printf '%s' "$S"
}
action() { # jar csrf json page action
  curl -s -b "$1" -H "X-Uruk-CSRF: $2" -H 'Content-Type: application/json' -d "$3" \
    "$BASE/_uruk/action/$4?__path=$5"
}

"$NK" --device cpu -c "$HERE/tests/apps/revoke/main.n" -o "$T/app" >"$T/build.out" 2>"$T/build.err" || {
  echo "cannot build"; cat "$T/build.err"; exit 2;
}
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
URUK_DB=$DB URUK_PORT=$PORT URUK_SUPERVISOR=1 URUK_POOLS=default:1 "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
A=$T/alice; B=$T/bob
login "$A" alice
login "$B" bob

# create the row, then render the editor so its durable check is submitted
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
action "$A" "$CSRF" '{"draft":"abcd"}' saveText /notes/1 >/dev/null
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
JOB=$(jobid_of "$PAGE")
[ -n "$JOB" ] && ok "the editor submitted a durable job" || bad "the editor submitted a durable job" "no job id in the page"

# an authorized stream is open when access is revoked
curl -s -N --max-time 8 -b "$A" "$BASE/_uruk/stream?__path=/notes/1&cursor=0" >"$T/sse" 2>/dev/null &
SSE=$!
sleep 1
TRANSFER=$(action "$A" "$CSRF" '{"who":2}' setOwner /notes/1)
has "the current owner can explicitly transfer the row" '"ok":true' "$TRANSFER"
check 403 "the former owner's page is refused after transfer" "$(code -b "$A" "$BASE/notes/1")"
check 403 "the former owner's fresh stream is refused after transfer" "$(stream_code -b "$A" "$BASE/_uruk/stream?__path=/notes/1&cursor=0")"
check 200 "the new owner can open the page" "$(code -b "$B" "$BASE/notes/1")"
wait "$SSE" 2>/dev/null
SSE=
lacks "the revoked stream did not publish the terminal result" '"event":"done"' "$(cat "$T/sse")"
lacks "the revoked stream did not publish the job result" '"result":7' "$(cat "$T/sse")"
check done "the ledger still records the finished job" "$(wait_state "$JOB" done)"
has "the row now belongs to the new owner" '"owner":2' "$(sqlite3 "$DB" 'select payload from uruk_rows where model="Note" and id=1;' 2>/dev/null)"

if [ $fail -eq 0 ]; then echo "revocation: all pass"; else echo "revocation: $fail FAIL"; exit 1; fi
