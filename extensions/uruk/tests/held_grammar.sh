#!/bin/sh
# held_grammar.sh — acceptance row 15: hold grammar after spelling returns 2,
# keep the note editable, then release grammar with 1 and publish the total 3.
# The fixture runs without the invocation supervisor so the shared release
# flag is visible to the worker threads in the same process.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8893}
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
state_of() { get -b "$A" "$BASE/_uruk/jobs/$1" | sed -n 's/.*"state":"\([a-z]*\)".*/\1/p'; }
wait_state() { # id, want
  i=0
  while [ $i -lt 100 ]; do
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

"$NK" --device cpu -c "$HERE/tests/apps/holdgrammar/main.n" -o "$T/app" >"$T/build.out" 2>"$T/build.err" || {
  echo "cannot build"; cat "$T/build.err"; exit 2;
}
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
URUK_DB=$DB URUK_PORT=$PORT URUK_POOLS=default:2 "$T/app" >"$T/log" 2>&1 &
SRV=$!
i=0
while [ $i -lt 100 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
A=$T/alice
login "$A" alice

PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
action "$A" "$CSRF" '{"draft":"abcd"}' saveText /notes/1 >/dev/null
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
JOB=$(jobid_of "$PAGE")
[ -n "$JOB" ] && ok "the editor submitted the proofread weave" || bad "the editor submitted the proofread weave" "no job id in the page"

# wait until spelling has finished and grammar is the held branch
i=0
while [ $i -lt 100 ]; do
  J=$(get -b "$A" "$BASE/_uruk/jobs/$JOB")
  case "$J" in
    *'"task":"spelling"'*'"task":"grammar"'*) break ;;
  esac
  sleep 0.1; i=$((i + 1))
done
has "spelling ran before grammar is released" '"task":"spelling"' "$J"
has "grammar is the held branch" '"task":"grammar"' "$J"
check running "the weave is still running while grammar is held" "$(state_of "$JOB")"

# the note remains editable while grammar is held
EDIT=$(action "$A" "$CSRF" '{"draft":"abcde"}' saveText /notes/1)
has "the note remains editable while grammar is held" '"ok":true' "$EDIT"
has "the edit committed" '"text":"abcde"' "$(sqlite3 "$DB" 'select payload from uruk_rows where model="Note" and id=1;' 2>/dev/null)"

# release grammar with 1; the held branch finishes and publishes 3
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
RELEASE=$(action "$A" "$CSRF" '{}' releaseGrammar /notes/1)
has "the release action commits" '"ok":true' "$RELEASE"
check done "the released weave finishes" "$(wait_state "$JOB" done)"
J=$(get -b "$A" "$BASE/_uruk/jobs/$JOB")
has "the terminal result is the published total 3" '"result":3' "$J"
has "grammar completed after the release" '"task":"grammar"' "$J"
PAGE=$(get -b "$A" "$BASE/notes/1")
has "the page publishes the total 3" '"v":3' "$PAGE"

if [ $fail -eq 0 ]; then echo "held_grammar: all pass"; else echo "held_grammar: $fail FAIL"; exit 1; fi
