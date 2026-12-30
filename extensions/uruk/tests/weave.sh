#!/bin/sh
# weave.sh — saved Weave values as `on`/`job` targets, end to end:
# multi-step dependency execution with the terminal projection, fanout,
# registered read-only worker operations for `read`, per-step bounded
# retries, recovery of a mid-graph step from the ledger, and the
# action-write/ledger two-phase commit (staged jobs).
#
#   sh extensions/uruk/tests/weave.sh [path-to-nk]
#
# The server runs with two workers in the default pool (URUK_POOLS=default:2)
# so the proofread branches can run together, and a tiny collector threshold,
# so a collection follows nearly every request and every step: what the host
# and the ledger keep must survive them. Recovery is tested by SIGKILLing the
# program mid-step and restarting it on the same URUK_DB.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8893}
PORT2=${PORT2:-8894}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
PROG=
# KEEP=1 leaves the build, the logs, the ledger and the cookie jars in the
# temp directory. ASAN=1 builds the emitted C with the address sanitizer
# and runs the program directly (with the leak detector on).
start_server() {
  if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
  if [ -n "$PROG" ]; then
    ASAN_OPTIONS=detect_leaks=1 NK_GC_THRESHOLD=65536 URUK_PORT=$PORT URUK_DB=$DB URUK_POOLS=default:2 \
      "$PROG" >>"$T/log" 2>&1 &
    SRV=$!
  else
    NK_GC_THRESHOLD=65536 URUK_PORT=$PORT URUK_DB=$DB URUK_POOLS=default:2 \
      "$NK" --device cpu "$HERE/tests/apps/weave/main.n" >>"$T/log" 2>&1 &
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
# poll /api/counted until it changes from $1 (timeout ~6s); prints the value
wait_counted() { # from
  i=0
  V=$(get -b "$A" "$BASE/api/counted" | sed -n 's/{"counted":\([0-9]*\)}/\1/p')
  while [ $i -lt 60 ]; do
    [ -n "$V" ] && [ "$V" != "$1" ] && break
    sleep 0.1
    V=$(get -b "$A" "$BASE/api/counted" | sed -n 's/{"counted":\([0-9]*\)}/\1/p')
    i=$((i + 1))
  done
  printf '%s' "$V"
}
act() { # jar, csrf, json, page-path → "body [status]"
  curl -s -b "$1" -H "X-Uruk-CSRF: $2" -H 'Content-Type: application/json' -d "$3" -w ' [%{http_code}]' \
    "$BASE/_uruk/action/updateText?__path=$4"
}
# the host's own code, as the C compiler sees it (generated programs compile
# with -w; this is the only place the fragment's warnings are visible).
fragment_diagnostics() { # <c file> → the diagnostics, one per line
  START=$(grep -n '==== extension: uruk ====' "$1" | cut -d: -f1)
  END=$(grep -n '^static void uf_init_reflection' "$1" | cut -d: -f1)
  cc -O1 -Wall -Wextra -fsyntax-only "$1" 2>&1 | sed -nE 's/^.*[^0-9]([0-9]+):[0-9]+: (warning|error): (.*)$/\1 \2: \3/p' | awk -v a="$START" -v b="$END" '$1 >= a && $1 < b' | cut -d' ' -f2-
}

echo "weave.sh: $NK"
echo "weave.sh: $BASE (ledger $DB)"

# ---- 0. the host's own code: not one compiler diagnostic in the fragment ----
"$NK" --device cpu --emit-c "$HERE/tests/apps/weave/main.n" -o "$T/app" >"$T/emit.log" 2>&1 || { echo "cannot emit"; cat "$T/emit.log"; exit 2; }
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
start_server
A="$T/alice"; A1="$T/alice1"; A2="$T/alice2"
login "$A" alice

# ---- 1. submit the page first so the pending state is observable ----
P2=$(get -b "$A" "$BASE/proof")
has "a pending weave binding renders the pending marker" 'data-uruk-b="0" data-uruk-p="1"' "$P2"
lacks "the pending page shows no result yet" 'Issues · <span data-uruk-b="0">8</span>' "$P2"

# ---- 2. the proofread weave: four steps, the terminal result projected ----
P=$(get -b "$A" "$BASE/api/proof")
has "the weave job runs its steps and projects the terminal result" '"r":8' "$P"
JP=$(jobid_of "$P")
NCLAIM=$(printf '%s' "$P" | grep -o '"event":"claimed"' | wc -l | tr -d ' ')
check 4 "the graph ran as four steps (source, spelling, grammar, total)" "$NCLAIM"
has "the steps' events name their tasks" '"task":"total"' "$P"
JJ=$(get -b "$A" "$BASE/_uruk/jobs/$JP")
has "the job's record names the weave" '"label":"weave:total"' "$JJ"
has "the job's record carries the result" '"result":8' "$JJ"
JQ2=$(get -b "$A" "$BASE/api/proof")
check "$JP" "the same weave, input and principal reuse the original job" "$(jobid_of "$JQ2")"
S=$(wait_state "$JP" done)
check done "the weave job completes while the page is served" "$S"
P3=$(get -b "$A" "$BASE/proof")
has "a fresh render publishes the projected terminal result" 'Issues · <span data-uruk-b="0">8</span>' "$P3"
lacks "the resolved page carries no pending marker" 'data-uruk-p="1"' "$P3"

# ---- 3. fanout: one call per element, the results collected as a list ----
B=$(get -b "$A" "$BASE/api/batch")
has "the fanout task runs per element and collects the list in completion order" '"r":[4,6,8,2]' "$B"
has "the fanout step names its task" '"task":"reports"' "$B"

# ---- 4. several terminals: the dict, and publishing needs a projection ----
SP=$(get -b "$A" "$BASE/api/split")
has "a several-terminal weave yields the dict keyed by terminal name" '"one":11' "$SP"
has "…the other terminal too" '"two":12' "$SP"
check 500 "publishing the ticket of a several-terminal weave fails closed" "$(code -b "$A" "$BASE/split")"
if grep -q 'terminal task' "$T/log"; then
  ok "the failure names the terminals and asks for a projection"
else
  bad "the failure names the terminals and asks for a projection" "no such line in the log"
fi

# ---- 5. registered read-only worker operations through `read` ----
check '{"n":2}' "a handler invokes a registered worker operation" "$(get -b "$A" "$BASE/api/spell/aabb")"
check 500 "an unregistered operation name fails closed" "$(code -b "$A" "$BASE/api/badop")"

# ---- 6. bounded retries carry the graph: the flaky middle step ----
F=$(get -b "$A" "$BASE/api/flaky")
has "the flaky graph is retried to done with its dependent fed" '"r":16' "$F"
NR=$(printf '%s' "$F" | grep -o '"event":"retried"' | wc -l | tr -d ' ')
check 2 "the middle step's two failed attempts are in the events" "$NR"

# ---- 7. recovery: SIGKILL mid-step, the rest finishes from the ledger ----
C=$(get -b "$A" "$BASE/api/chain")
JC=$(jobid_of "$C")
sleep 0.5
kill_server
[ -f "$DB" ] && ok "the ledger survives the kill" || bad "the ledger survives the kill" "no $DB"
start_server
login "$A" alice   # a session is memory: the restart dropped it
R=$(wait_state "$JC" done)
check done "the killed weave job finishes after the restart" "$R"
CJ=$(get -b "$A" "$BASE/_uruk/jobs/$JC")
has "step 2's input came from step 1's stored result (37+5)" '"result":42' "$CJ"
NCC=$(printf '%s' "$CJ" | grep -o '"event":"claimed"' | wc -l | tr -d ' ')
if [ "$NCC" -ge 2 ]; then ok "the events show the attempts of both runs ($NCC claims)"; else bad "the events show the attempts of both runs" "$NCC claim(s)"; fi

# ---- 8. the action's write and its job commit together ----
# 8a. a rolled-back action discards its job: a stale save (409) never runs it
login "$A1" alice
login "$A2" alice
CS1=$(csrf_of "$(get -b "$A1" "$BASE/plain/9")")
CS2=$(csrf_of "$(get -b "$A2" "$BASE/plain/9")")
case "$(act "$A2" "$CS2" '{"draft":"one"}' /plain/9)" in
  '{"ok":true,"changed":1,'*' [200]') ok "the first save commits (A2 creates the row)" ;;
  *) bad "the first save commits (A2 creates the row)" "save failed" ;;
esac
FIRST=$(wait_counted 0)
check 1 "the first committed action's job runs" "$FIRST"
case "$(act "$A1" "$CS1" '{"draft":"two"}' /plain/9)" in
  *'[409]') ok "the stale save conflicts (A1 still expects revision 0)" ;;
  *) bad "the stale save conflicts (A1 still expects revision 0)" "$(act "$A1" "$CS1" '{"draft":"two"}' /plain/9 | cut -c1-120)" ;;
esac
sleep 0.8
check '{"counted":1}' "the rolled-back action leaves the earlier count unchanged" "$(get -b "$A" "$BASE/api/counted")"
# 8b. a committed action runs its job, and a retried save reuses it
case "$(act "$A2" "$CS2" '{"draft":"two"}' /plain/9)" in
  '{"ok":true,"changed":1,'*' [200]') ok "the second save commits (A2 owns the row)" ;;
  *) bad "the second save commits (A2 owns the row)" "save failed" ;;
esac
CV=$(wait_counted 1)
check 2 "the committed action's weave job runs once the action commits" "$CV"
act "$A2" "$(csrf_of "$(get -b "$A2" "$BASE/plain/9")")" '{"draft":"two"}' /plain/9 >/dev/null
check '{"counted":2}' "a save of the same text reuses the original job" "$(get -b "$A" "$BASE/api/counted")"

# ---- 9. no ledger: the action fails before the write lands ----
stop_server
B2=$T/nowhere/ledger.db
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT2/tcp" >/dev/null 2>&1; sleep 0.3; fi
if [ -n "$PROG" ]; then
  NK_GC_THRESHOLD=65536 URUK_PORT=$PORT2 URUK_DB=$B2 URUK_POOLS=default:2 "$PROG" >>"$T/log2" 2>&1 &
  SRV2=$!
else
  NK_GC_THRESHOLD=65536 URUK_PORT=$PORT2 URUK_DB=$B2 URUK_POOLS=default:2 \
    "$NK" --device cpu "$HERE/tests/apps/weave/main.n" >>"$T/log2" 2>&1 &
  SRV2=$!
fi
i=0
while [ $i -lt 300 ]; do
  curl -s -o /dev/null --max-time 1 "http://127.0.0.1:$PORT2/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
B2BASE=http://127.0.0.1:$PORT2
AB="$T/aliceb"
curl -s -o /dev/null -c "$AB" -d "user=alice" "$B2BASE/_uruk/login"
BEFORE=$(curl -s -b "$AB" "$B2BASE/api/note/1")
CSB=$(csrf_of "$(curl -s -b "$AB" "$B2BASE/plain/1")")
case "$(curl -s -b "$AB" -H "X-Uruk-CSRF: $CSB" -H 'Content-Type: application/json' -d '{"draft":"x"}' -w ' [%{http_code}]' "$B2BASE/_uruk/action/updateText?__path=/plain/1")" in
  *'[500]'*) ok "an action whose job cannot be staged fails" ;;
  *) bad "an action whose job cannot be staged fails" "the action was not refused" ;;
esac
check "$BEFORE" "the failed action's write did not land (the note is unchanged)" "$(curl -s -b "$AB" "$B2BASE/api/note/1")"
if [ -n "$SRV2" ]; then
  if [ -n "$PROG" ]; then kill -TERM "$SRV2" 2>/dev/null; else pkill -TERM -P "$SRV2" 2>/dev/null; kill -TERM "$SRV2" 2>/dev/null; fi
  wait $SRV2 2>/dev/null
fi

# ---- 10. the log, and the store after every collection ----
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
if [ $fail -eq 0 ]; then echo "weave: all pass"; else echo "weave: $fail FAIL"; exit 1; fi
