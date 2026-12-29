#!/bin/sh
# ticketauth.sh — a ticket is an application value, not a capability. A
# forged {__uruk_job:id} map must not read another principal's job through
# status, events, result, or show.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8894}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
stop_server() {
  [ -n "$SRV" ] || return 0
  kill -KILL "$SRV" 2>/dev/null
  wait "$SRV" 2>/dev/null
  SRV=
}
trap 'stop_server; rm -rf "$T"' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $(printf '%s' "$3" | cut -c1-180)" ;; esac; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
get() { curl -s "$@"; }
login() { curl -s -o /dev/null -c "$1" -d "user=$2" "$BASE/_uruk/login"; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
jobid_of() { printf '%s' "$1" | sed -n 's/.*"job":\([0-9]*\).*/\1/p' | head -1; }
action() { # jar csrf json page action
  curl -s -o "$T/last" -w '%{http_code}' -b "$1" -H "X-Uruk-CSRF: $2" \
    -H 'Content-Type: application/json' -d "$3" "$BASE/_uruk/action/$4?__path=$5"
}

"$NK" --device cpu -c "$HERE/tests/apps/ticketauth/main.n" -o "$T/app" >"$T/build.out" 2>"$T/build.err" || {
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

MADE=$(get -b "$A" "$BASE/api")
JOB=$(jobid_of "$MADE")
[ -n "$JOB" ] && ok "Alice created a job" || bad "Alice created a job" "no job id in $MADE"
PAGE=$(get -b "$B" "$BASE/steal")
CSRF=$(csrf_of "$PAGE")

for OP in stealStatus stealEvents stealResult stealShow; do
  STATUS=$(action "$B" "$CSRF" "{\"t\":{\"__uruk_job\":$JOB}}" "$OP" /steal)
  check 500 "Bob cannot use $OP on Alice's ticket" "$STATUS"
  has "$OP names the ownership refusal" "job $JOB is not yours" "$(cat "$T/log")"
done

check 200 "Alice can still read her own job" "$(code -b "$A" "$BASE/_uruk/jobs/$JOB")"
check 403 "Bob cannot read Alice's job over HTTP" "$(code -b "$B" "$BASE/_uruk/jobs/$JOB")"
has "Alice's job result is unchanged" '"result":5' "$(get -b "$A" "$BASE/_uruk/jobs/$JOB")"

if [ $fail -eq 0 ]; then echo "ticketauth: all pass"; else echo "ticketauth: $fail FAIL"; exit 1; fi
