#!/bin/sh
# jobs.sh — the durable-jobs vertical slice of Nmerkar-Uruk.md end to end:
# named pools (`on`), durable submission (`job`), the frozen worker input
# (`input`), recurring work (`every`), tickets (status/result/events/
# cancel), bounded retries, cancellation, idempotency keys, the SQLite
# ledger, worker recovery after a hard kill, the pending-binding
# lifecycle, and the event stream with replay.
#
#   sh extensions/uruk/tests/jobs.sh [path-to-nk]
#
# The server runs with one worker in the default pool (URUK_POOLS=default:1)
# so a second slow job queues — that is what makes cancel-of-queued
# testable — and a tiny collector threshold, so a collection follows
# nearly every request: what the host and the ledger keep must survive
# them. Recovery is tested by killing the program with SIGKILL mid-run
# and restarting it on the same URUK_DB.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8891}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
PROG=
# KEEP=1 leaves the build, the log, the ledger and the cookie jars in the
# temp directory. ASAN=1 builds the emitted C with the address sanitizer
# (the link line gains -lsqlite3, the ledger's library) and runs the
# program directly instead of through nk — with the leak detector on, the
# host must exit with nothing leaked.
# `nk prog.n` runs the compiled program as a child: to kill the *program*
# (the ledger's writer), kill the child first, then nk.
start_server() {
  # a stray server of an interrupted run must not answer for this one
  # (a cache-built binary has an unguessable name: kill by port)
  if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
  if [ -n "$PROG" ]; then
    ASAN_OPTIONS=detect_leaks=1 NK_GC_THRESHOLD=65536 URUK_PORT=$PORT URUK_DB=$DB URUK_POOLS=default:1 \
      "$PROG" >>"$T/log" 2>&1 &
    SRV=$!
  else
    NK_GC_THRESHOLD=65536 URUK_PORT=$PORT URUK_DB=$DB URUK_POOLS=default:1 \
      "$NK" --device cpu "$HERE/tests/apps/jobs/main.n" >>"$T/log" 2>&1 &
    SRV=$!
  fi
  i=0
  while [ $i -lt 300 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
    i=$((i + 1)); sleep 0.1
  done
}
stop_server() {
  [ -n "$SRV" ] || return 0
  if [ -n "$PROG" ]; then
    kill -TERM "$SRV" 2>/dev/null
  else
    pkill -TERM -P "$SRV" 2>/dev/null
    kill -TERM "$SRV" 2>/dev/null
  fi
  wait $SRV 2>/dev/null
  SRV=
}
kill_server() { # SIGKILL the program mid-run, then nk
  [ -n "$SRV" ] || return 0
  if [ -n "$PROG" ]; then
    kill -KILL "$SRV" 2>/dev/null
  else
    pkill -KILL -P "$SRV" 2>/dev/null
    kill -KILL "$SRV" 2>/dev/null
  fi
  wait $SRV 2>/dev/null
  SRV=
}
trap 'stop_server; if [ "${KEEP:-0}" = 1 ]; then echo "kept: $T"; else rm -rf "$T"; fi' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
check() { # want, name, got
  if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi
}
has() { # name, got, pattern
  case "$3" in
    *"$2"*) ok "$1" ;;
    *) bad "$1" "no '$2' in: $(printf '%s' "$3" | cut -c1-150)" ;;
  esac
}
lacks() { # name, got, pattern
  case "$3" in
    *"$2"*) bad "$1" "found '$2'" ;;
    *) ok "$1" ;;
  esac
}
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
get() { curl -s "$@"; }
login() { curl -s -o /dev/null -c "$1" -d "user=$2" "$BASE/_uruk/login"; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
jobid_of() { printf '%s' "$1" | sed -n 's/.*"job":\([0-9]*\).*/\1/p' | head -1; }
state_of() { get -b "$A" "$BASE/_uruk/jobs/$1" | sed -n 's/.*"state":"\([a-z]*\)".*/\1/p'; }
# poll a job's state until it is one of want1|want2 (timeout ~8s)
wait_state() { # id, want1[, want2]
  i=0
  while [ $i -lt 80 ]; do
    S=$(state_of "$1")
    case "$S" in
      "$2" | "${3:-}") printf '%s' "$S"; return 0 ;;
    esac
    sleep 0.1
    i=$((i + 1))
  done
  printf '%s' "$S"
}
# the host's own code, as the C compiler sees it (generated programs
# compile with -w; this is the only place the fragment's warnings are
# visible). The path is not part of the match.
fragment_diagnostics() { # <c file> → the diagnostics, one per line
  START=$(grep -n '==== extension: uruk ====' "$1" | cut -d: -f1)
  END=$(grep -n '^static void uf_init_reflection' "$1" | cut -d: -f1)
  cc -O1 -Wall -Wextra -fsyntax-only "$1" 2>&1 | sed -nE 's/^.*[^0-9]([0-9]+):[0-9]+: (warning|error): (.*)$/\1 \2: \3/p' | awk -v a="$START" -v b="$END" '$1 >= a && $1 < b' | cut -d' ' -f2-
}

echo "jobs.sh: $NK"
echo "jobs.sh: $BASE (ledger $DB)"

# ---- 0. the host's own code: not one compiler diagnostic in the fragment ----
"$NK" --device cpu --emit-c "$HERE/tests/apps/jobs/main.n" -o "$T/app" >"$T/emit.log" 2>&1 || { echo "cannot emit"; cat "$T/emit.log"; exit 2; }
if command -v cc >/dev/null 2>&1; then
  fragment_diagnostics "$T/app.c" >"$T/frag.txt"
  if [ -s "$T/frag.txt" ]; then
    bad "the fragment compiles without a diagnostic" "$(wc -l < "$T/frag.txt" | tr -d ' ') diagnostic(s): $(head -2 "$T/frag.txt" | cut -c1-110 | tr '\n' '|')"
  else
    ok "the fragment compiles without a diagnostic (-Wall -Wextra)"
  fi
fi
if [ "${ASAN:-0}" = 1 ]; then
  cc -O0 -g -w -fsanitize=address -fno-omit-frame-pointer -o "$T/prog" "$T/app.c" -lpthread -lm -lsqlite3 || { echo "cannot build (ASAN)"; exit 2; }
  PROG=$T/prog
fi

# ---- the server ----
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
start_server
A="$T/alice"; B="$T/bob"
login "$A" alice
login "$B" bob

# ---- 1. the quick job: submission, a worker claims it, `result` waits ----
Q=$(get -b "$A" "$BASE/api/quick")
has "a quick job runs in the pool and result waits for it" '"r":5' "$Q"

# ---- 2. idempotency: the same submission is the same job ----
S1=$(get -b "$A" "$BASE/api/slow/1")
J1=$(jobid_of "$S1")
S2=$(get -b "$A" "$BASE/api/slow/1")
J2=$(jobid_of "$S2")
check "$J1" "the same target, input and principal reuse the original job (idempotency key)" "$J2"
case "$S1" in
  *'"st":"running"'*|*'"st":"queued"'*) ok "a submitted job shows its status" ;;
  *) bad "a submitted job shows its status" "no state in '$S1'" ;;
esac
case "$J1" in
  ''|*[!0-9]*) bad "the events carry the job id" "no id in '$S1'"; J1=0 ;;
  *) ok "the events carry the job id ($J1)" ;;
esac

# ---- 3. the frozen input: `input` inside a worker ----
act() { # jar, csrf, json, page-path → "body [status]"
  curl -s -b "$1" -H "X-Uruk-CSRF: $2" -H 'Content-Type: application/json' -d "$3" -w ' [%{http_code}]' \
    "$BASE/_uruk/action/updateText?__path=$4"
}
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
case "$(act "$A" "$CSRF" '{"draft":"urika"}' /notes/1)" in
  '{"ok":true,"changed":1,'*' [200]') ok "the save commits" ;;
  *) bad "the save commits" "$(act "$A" "$CSRF" '{"draft":"urika"}' /notes/1 | cut -c1-120)" ;;
esac
E=$(get -b "$A" "$BASE/api/echo/1")
has "a worker reads its frozen input through the input op" '"r":5' "$E"

# ---- 4. the pending-binding lifecycle: pending, then the result ----
P=$(get -b "$A" "$BASE/slow")
has "a pending binding renders the pending marker" 'data-uruk-b="0" data-uruk-p="1"' "$P"
lacks "the pending page shows no result yet" 'Issues · 7' "$P"
SP=$(jobid_of "$(get -b "$A" "$BASE/api/slow/9")")
SLOWSTATE=$(wait_state "$SP" done)
check done "the slow job completes while the page is served" "$SLOWSTATE"
P2=$(get -b "$A" "$BASE/slow")
has "a fresh render of the same job publishes its result" 'Issues · <span data-uruk-b="0">7</span>' "$P2"
lacks "the resolved page carries no pending marker" 'data-uruk-p="1"' "$P2"
# a new input is a new job (a new generation)
P3=$(get -b "$A" "$BASE/api/slow/8")
J8=$(jobid_of "$P3")
if [ "$J8" != "$SP" ] && [ -n "$J8" ]; then ok "a different input submits a new job ($J8)"; else bad "a different input submits a new job" "same id '$J8'"; fi

# ---- 5. bounded retries: the flaky worker fails twice, done on the third ----
F=$(get -b "$A" "$BASE/api/flaky")
has "a job that dies twice is retried to done" '"r":42' "$F"
NR=$(printf '%s' "$F" | grep -o '"event":"retried"' | wc -l | tr -d ' ')
check 2 "two failed attempts are in the events as retries" "$NR"
JF=$(jobid_of "$F")
F2=$(get -b "$A" "$BASE/api/flaky")
check "$JF" "the flaky job is idempotent too (one job, its history)" "$(jobid_of "$F2")"

# ---- 6. recurring work: `every` fires on its schedule ----
TN1=$(get -b "$A" "$BASE/api/ticks" | sed -n 's/{"ticks":\([0-9]*\)}/\1/p')
sleep 1.6
TN2=$(get -b "$A" "$BASE/api/ticks" | sed -n 's/{"ticks":\([0-9]*\)}/\1/p')
if [ -n "$TN1" ] && [ -n "$TN2" ] && [ "$TN2" -gt "$TN1" ] && [ "$TN2" -gt 0 ]; then
  ok "the ticker fires on its schedule ($TN1 → $TN2)"
else
  bad "the ticker fires on its schedule" "ticks did not advance ($TN1 → $TN2)"
fi

# ---- 7. an action commits its writes and its job together ----
TIN=$(get -b "$A" "$BASE/api/indexed" | sed -n 's/{"indexed":\([0-9]*\)}/\1/p')
CSRF=$(csrf_of "$(get -b "$A" "$BASE/notes/1")")
case "$(act "$A" "$CSRF" '{"draft":"second note"}' /notes/1)" in
  '{"ok":true,"changed":1,'*' [200]') ok "the second save commits" ;;
  *) bad "the second save commits" "action failed" ;;
esac
i=0
while [ $i -lt 40 ]; do
  TI2=$(get -b "$A" "$BASE/api/indexed" | sed -n 's/{"indexed":\([0-9]*\)}/\1/p')
  [ -n "$TI2" ] && [ "$TI2" -gt "$TIN" ] && break
  sleep 0.1
  i=$((i + 1))
done
if [ -n "$TI2" ] && [ "$TI2" -eq $((TIN + 1)) ]; then
  ok "the action's indexing job runs once the action commits ($TIN → $TI2)"
else
  bad "the action's indexing job runs once the action commits" "$TIN → '$TI2'"
fi
# a retried save of the same text reuses the original job (the operation key)
act "$A" "$(csrf_of "$(get -b "$A" "$BASE/notes/1")")" '{"draft":"second note"}' /notes/1 >/dev/null
TI3=$(get -b "$A" "$BASE/api/indexed" | sed -n 's/{"indexed":\([0-9]*\)}/\1/p')
check "$TI2" "a save of the same text reuses the original indexing job" "$TI3"

# ---- 8. tickets: the ops surface and the host endpoint ----
JQ=$(jobid_of "$(get -b "$A" "$BASE/api/quick")")
JJSON=$(get -b "$A" "$BASE/_uruk/jobs/$JQ")
has "the host endpoint reports the job" "\"id\":$JQ" "$JJSON"
has "the host endpoint reports the state" '"state":"done"' "$JJSON"
has "the host endpoint reports the result" '"result":5' "$JJSON"
has "the host endpoint reports the events" '"event":"submitted"' "$JJSON"
check 401 "an anonymous job query answers 401" "$(code "$BASE/_uruk/jobs/$JQ")"
check 403 "another user's job answers 403" "$(code -b "$B" "$BASE/_uruk/jobs/$JQ")"
check 404 "an unknown job answers 404" "$(code -b "$A" "$BASE/_uruk/jobs/99999")"

# ---- 9. cancellation: queued now, running after its attempt ----
# (one worker: /api/slow/3 holds it, /api/slow/4 is queued)
S3=$(get -b "$A" "$BASE/api/slow/3")
J3=$(jobid_of "$S3")
S4=$(get -b "$A" "$BASE/api/slow/4")
J4=$(jobid_of "$S4")
CSRF=$(csrf_of "$(get -b "$A" "$BASE/notes/1")")
C4=$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -X POST -w ' [%{http_code}]' "$BASE/_uruk/jobs/$J4/cancel")
has "a queued job cancels at once" '"state":"cancelled"' "$C4"
check cancelled "the cancelled job stays cancelled" "$(state_of "$J4")"
C4B=$(curl -s -b "$B" -H "X-Uruk-CSRF: $(csrf_of "$(get -b "$B" "$BASE/notes/2")")" -X POST -w ' [%{http_code}]' "$BASE/_uruk/jobs/$J3/cancel")
has "another user cannot cancel it" '"error":"job '$J3' is not yours"' "$C4B"
curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -X POST "$BASE/_uruk/jobs/$J3/cancel" >/dev/null
S3F=$(wait_state "$J3" cancelled done)
check cancelled "a running job cancels after its current attempt" "$S3F"

# ---- 10. the event stream: live frames, and replay from the cursor ----
rm -f "$T/sse"
curl -s -N --max-time 6 -b "$A" "$BASE/_uruk/stream" >"$T/sse" 2>/dev/null &
SSE=$!
sleep 0.5
J5=$(jobid_of "$(get -b "$A" "$BASE/api/slow/5")")
sleep 1.5
kill $SSE 2>/dev/null
wait $SSE 2>/dev/null
has "the stream carries the job's completion" "\"job\":$J5" "$(cat "$T/sse")"
has "the stream carries the binding it patches" '"binding":"issues"' "$(cat "$T/sse")"
has "the stream carries the result" '"result":7' "$(cat "$T/sse")"
LASTID=$(sed -n 's/^id: \([0-9]*\)/\1/p' "$T/sse" | tail -1)
# what the client missed while disconnected:
J6=$(jobid_of "$(get -b "$A" "$BASE/api/slow/6")")
wait_state "$J6" done >/dev/null
rm -f "$T/sse2"
curl -s -N --max-time 2 -b "$A" -H "Last-Event-ID: $LASTID" "$BASE/_uruk/stream" >"$T/sse2" 2>/dev/null
has "a reconnect replays what was missed (Last-Event-ID)" "\"job\":$J6" "$(cat "$T/sse2")"
check 401 "an anonymous stream answers 401" "$(code "$BASE/_uruk/stream")"

# ---- 11. recovery: SIGKILL mid-run, restart on the same ledger ----
J7=$(jobid_of "$(get -b "$A" "$BASE/api/slow/7")")
sleep 0.4
kill_server
[ -f "$DB" ] && ok "the ledger survives the kill" || bad "the ledger survives the kill" "no $DB"
start_server
login "$A" alice   # a session is memory: the restart dropped it
R=$(wait_state "$J7" done)
check done "the killed job is requeued and finishes after the restart" "$R"
RJSON=$(get -b "$A" "$BASE/_uruk/jobs/$J7")
has "the recovered job's result is the worker's" '"result":7' "$RJSON"
NCLAIM=$(printf '%s' "$RJSON" | grep -o '"event":"claimed"' | wc -l | tr -d ' ')
if [ "$NCLAIM" -ge 2 ]; then ok "the events show the attempts of both runs ($NCLAIM claims)"; else bad "the events show the attempts of both runs" "$NCLAIM claim(s)"; fi
# a job that was already done is not re-run:
check done "a completed job stays done after the restart" "$(state_of "$JQ")"
RQ=$(get -b "$A" "$BASE/api/quick")
has "a completed job's result is served from the ledger (no re-run)" '"r":5' "$RQ"
# the schedule survived too:
TN3=$(get -b "$A" "$BASE/api/ticks" | sed -n 's/{"ticks":\([0-9]*\)}/\1/p')
sleep 1.4
TN4=$(get -b "$A" "$BASE/api/ticks" | sed -n 's/{"ticks":\([0-9]*\)}/\1/p')
if [ -n "$TN3" ] && [ -n "$TN4" ] && [ "$TN4" -gt "$TN3" ]; then
  ok "the schedule survives the restart ($TN3 → $TN4)"
else
  bad "the schedule survives the restart" "ticks did not advance ($TN3 → $TN4)"
fi

# ---- 12. the log, and the store after every collection ----
stop_server
if grep -q 'signal 11\|Segmentation\|failed in the host\|AddressSanitizer' "$T/log"; then
  bad "server log" "$(grep -m1 'signal 11\|Segmentation\|failed in the host\|AddressSanitizer' "$T/log" | cut -c1-160)"
else
  ok "server log clean: no crash, no host failure"
fi
if [ "${ASAN:-0}" = 1 ]; then
  if grep -q 'SUMMARY: AddressSanitizer' "$T/log"; then bad "the host exits with nothing leaked" "$(grep -m1 'SUMMARY: AddressSanitizer' "$T/log" | cut -c1-120)"
  else ok "the host exits with nothing leaked (LeakSanitizer, after every request above)"; fi
else
  echo "  --    the sanitizer run is opt-in (ASAN=1)"
fi
if [ $fail -eq 0 ]; then echo "jobs: all pass"; else echo "jobs: $fail FAIL"; exit 1; fi
