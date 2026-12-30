#!/bin/sh
# review.sh — regression gates for the final Uruk review findings.
# Each section exercises a concrete counterexample rather than just checking
# that the existing acceptance suite is still green.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
cd "$REPO" || exit 2
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-review.XXXXXX")
SRV=
CURLPID=
stop_server() {
  [ -n "$CURLPID" ] && { kill "$CURLPID" 2>/dev/null; wait "$CURLPID" 2>/dev/null; CURLPID=; }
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
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $(printf '%s' "$3" | cut -c1-180)" ;; esac; }
lacks() { case "$3" in *"$2"*) bad "$1" "found '$2'" ;; *) ok "$1" ;; esac; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
get() { curl -s "$@"; }
login() { curl -s -o /dev/null -c "$1" -d user=alice "$2/_uruk/login"; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
start_server() { # app port [extra env ...]
  app=$1; port=$2; shift 2
  env URUK_DB="$T/$port.db" URUK_PORT="$port" "$@" "$app" >"$T/$port.log" 2>&1 &
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "http://127.0.0.1:$port/_uruk/me" && return 0
    i=$((i + 1)); sleep 0.1
  done
  return 1
}

# ---- R2/R8/R9: action contracts, extra keys, contract/path and manifest ----
"$NK" --device cpu -c "$HERE/tests/apps/action_contract/main.n" -o "$T/action" >"$T/action.build" 2>&1 || { echo "cannot build action fixture"; cat "$T/action.build"; exit 2; }
start_server "$T/action" 8910 || { echo "action fixture did not start"; cat "$T/8910.log"; exit 2; }
A="$T/action.alice"; login "$A" http://127.0.0.1:8910
PAGE=$(get -b "$A" http://127.0.0.1:8910/x/1)
CSRF=$(csrf_of "$PAGE")
has "the hydration schema carries an inferred numeric type" '"type":"number"' "$PAGE"
R=$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"__args":["not-a-number"],"__contract":1}' -w ' [%{http_code}]' \
  'http://127.0.0.1:8910/_uruk/action/calc?__path=/x/1')
has "a forged string is rejected for a numeric action argument" 'expects number, got str' "$R"
has "the forged string is a 400" '[400]' "$R"
R=$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"__order":["draft"],"draft":3,"id":999,"__contract":1}' -w ' [%{http_code}]' \
  'http://127.0.0.1:8910/_uruk/action/calc?__path=/x/1')
has "an extra id is rejected even with __order" "does not accept browser argument 'id'" "$R"
has "the extra id is a 400" '[400]' "$R"
R=$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' \
  -d '{"__order":["draft"],"draft":3,"__contract":1}' \
  'http://127.0.0.1:8910/_uruk/action/calc?__path=/x/1')
has "a valid action answer carries contract version 1" '"contract":1' "$R"
if python3 - "$R" <<'PY'
import json, sys
r = json.loads(sys.argv[1])
assert '"path":"/x/1"' in r.get('html', ''), r.get('html', '')[:200]
PY
then
  ok "the re-rendered data block names the page path"
else
  bad "the re-rendered data block names the page path" "$(printf '%s' "$R" | cut -c1-180)"
fi
stop_server
"$NK" uruk build "$HERE/tests/apps/idempotency/main.n" -o "$T/idem_pkg" >"$T/idem.build" 2>&1 || { echo "cannot build idempotency manifest fixture"; cat "$T/idem.build"; exit 2; }
has "the deployment manifest carries action job grants" '"jobs":["main:countjob"]' "$(cat "$T/idem_pkg.uruk.json")"

# ---- R3/R11: pending/error fallback and local-only login redirect ----
"$NK" --device cpu -c "$HERE/tests/apps/pending_error/main.n" -o "$T/pending" >"$T/pending.build" 2>&1 || { echo "cannot build pending fixture"; cat "$T/pending.build"; exit 2; }
start_server "$T/pending" 8911 || { echo "pending fixture did not start"; cat "$T/8911.log"; exit 2; }
A="$T/pending.alice"; login "$A" http://127.0.0.1:8911
P=$(get -b "$A" http://127.0.0.1:8911/p)
has "a pending binding renders the pending fallback text" '>Checking</span>' "$P"
sleep 1
P=$(get -b "$A" http://127.0.0.1:8911/p)
has "a failed binding renders the error fallback instead of a 500" '>Check failed</span>' "$P"
check 200 "the failed binding page still answers 200" "$(code -b "$A" http://127.0.0.1:8911/p)"
H=$(curl -s -o /dev/null -D - -d user=alice 'http://127.0.0.1:8911/_uruk/login?next=//example.com' | tr -d '\r')
has "a protocol-relative login redirect is refused" 'Location: /' "$H"
lacks "the external redirect is not emitted" 'Location: //example.com' "$H"
stop_server

# ---- R13: a failed supervised commit does not leak shared-variable changes ----
"$NK" --device cpu -c "$HERE/tests/apps/supervisor_rollback/main.n" -o "$T/rollback" >"$T/rollback.build" 2>&1 || { echo "cannot build rollback fixture"; cat "$T/rollback.build"; exit 2; }
start_server "$T/rollback" 8915 URUK_SUPERVISOR=1 URUK_SUPERVISOR_POOL=1 || { echo "rollback fixture did not start"; cat "$T/8915.log"; exit 2; }
A="$T/rollback.alice"; A2="$T/rollback.alice2"; login "$A" http://127.0.0.1:8915; login "$A2" http://127.0.0.1:8915
PAGE_A=$(get -b "$A" http://127.0.0.1:8915/notes/1)
PAGE_A2=$(get -b "$A2" http://127.0.0.1:8915/notes/1)
CSRF_A=$(csrf_of "$PAGE_A"); CSRF_A2=$(csrf_of "$PAGE_A2")
R=$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF_A" -H 'Content-Type: application/json' \
  -d '{"draft":"one"}' -w ' [%{http_code}]' 'http://127.0.0.1:8915/_uruk/action/bump?__path=/notes/1')
has "the first supervised action commits" '[200]' "$R"
R=$(curl -s -b "$A2" -H "X-Uruk-CSRF: $CSRF_A2" -H 'Content-Type: application/json' \
  -d '{"draft":"two"}' -w ' [%{http_code}]' 'http://127.0.0.1:8915/_uruk/action/bump?__path=/notes/1')
has "the stale supervised action is refused" '[409]' "$R"
check '{"c":1}' "the refused action does not merge its shared-variable increment" "$(get -b "$A" http://127.0.0.1:8915/api/count)"
stop_server

# ---- R4: long, shared-prefix writes get distinct operation keys ----
"$NK" --device cpu -c "$HERE/tests/apps/idempotency/main.n" -o "$T/idem" >"$T/idem.build2" 2>&1 || { echo "cannot build idempotency fixture"; cat "$T/idem.build2"; exit 2; }
start_server "$T/idem" 8912 || { echo "idempotency fixture did not start"; cat "$T/8912.log"; exit 2; }
A="$T/idem.alice"; login "$A" http://127.0.0.1:8912
PAGE=$(get -b "$A" http://127.0.0.1:8912/notes/1)
CSRF=$(csrf_of "$PAGE")
python3 - "$A" "$CSRF" <<'PY'
import json, subprocess, sys
jar, csrf = sys.argv[1:]
for suffix in ("1", "2"):
    body = json.dumps({"__order": ["draft"], "draft": "A" * 700 + suffix, "__contract": 1})
    r = subprocess.run(["curl", "-s", "-o", "/dev/null", "-w", "%{http_code}", "-b", jar,
                        "-H", "X-Uruk-CSRF: " + csrf, "-H", "Content-Type: application/json",
                        "-d", body, "http://127.0.0.1:8912/_uruk/action/saveText?__path=/notes/1"],
                       capture_output=True, text=True)
    if r.stdout != "200":
        raise SystemExit("action failed: " + r.stdout + r.stderr)
PY
[ $? -eq 0 ] || { bad "the two long drafts were accepted" "see the python failure above"; }
sleep 1
check 2 "two distinct long drafts create two jobs" "$(sqlite3 "$T/8912.db" 'select count(*) from jobs;')"
check '{"r":2}' "the indexing worker ran for both distinct drafts" "$(get -b "$A" http://127.0.0.1:8912/api/ran)"
stop_server

# ---- R6: a trusted command can inspect its own service job ----
(cd "$REPO" && URUK_DB="$T/trusted.db" "$NK" --device cpu "$HERE/tests/apps/trusted_ticket/main.n") >"$T/trusted.out" 2>"$T/trusted.err"
rc=$?
check 0 "the trusted ticket command succeeds" "$rc"
has "the trusted ticket returns the worker result" '6' "$(cat "$T/trusted.out")"

# ---- R7: fanout worker bound and completion order ----
"$NK" --device cpu -c "$HERE/tests/apps/fanout_bound/main.n" -o "$T/fanout_bound" >"$T/fanout.build" 2>&1 || { echo "cannot build fanout fixture"; cat "$T/fanout.build"; exit 2; }
start_server "$T/fanout_bound" 8913 URUK_POOLS=default:4 || { echo "fanout fixture did not start"; cat "$T/8913.log"; exit 2; }
A="$T/fanout.alice"; login "$A" http://127.0.0.1:8913
curl -s -b "$A" http://127.0.0.1:8913/api/batch >"$T/fanout.response" 2>/dev/null & CURLPID=$!
sleep 0.4
RUNNING=$(sqlite3 "$T/8913.db" "select count(*) from steps where fanout_parent<>0 and state='running';")
if [ "$RUNNING" -le 2 ]; then ok "the fanout worker count bounds running item steps"; else bad "the fanout worker count bounds running item steps" "running=$RUNNING"; fi
stop_server

# ---- R10/R12: multi-TU build, route-scoped explain, client literal filtering ----
mkdir -p "$T/mtu"
cat >"$T/mtu/main.n" <<'EOF'
use "uruk"
"/" home page
ret serve
home:
  "<p>{double(3)}</p>"
  ret html
EOF
cat >"$T/mtu/lib.n" <<'EOF'
pub double: n!
  ret n loose 2 mul strict
EOF
"$NK" uruk build "$T/mtu/main.n" "$T/mtu/lib.n" -o "$T/mtu_app" >"$T/mtu.out" 2>"$T/mtu.err" || { echo "cannot build multi-TU fixture"; cat "$T/mtu.err"; exit 2; }
check 1 "a multi-TU Uruk build produces the application" "$(test -x "$T/mtu_app" && echo 1 || echo 0)"
start_server "$T/mtu_app" 8914 || { echo "multi-TU fixture did not start"; cat "$T/8914.log"; exit 2; }
A="$T/mtu.alice"; login "$A" http://127.0.0.1:8914
has "the multi-TU helper renders through the template" '>6</span>' "$(get -b "$A" http://127.0.0.1:8914/)"
stop_server
"$NK" uruk explain comp/tests/urukcli/app.n /notes/17 >"$T/explain.out" 2>"$T/explain.err" || { echo "uruk explain failed"; cat "$T/explain.err"; exit 2; }
has "route-scoped explain includes the action write" 'Note.text comp=49' "$(cat "$T/explain.out")"
lacks "route-scoped explain does not include an unrelated route" '/api/notes/:id' "$(cat "$T/explain.out")"
"$NK" uruk build "$HERE/tests/apps/client_leak/main.n" -o "$T/leak" >"$T/leak.out" 2>"$T/leak.err" || { echo "cannot build client fixture"; cat "$T/leak.err"; exit 2; }
lacks "the client module does not embed an unreachable server literal" 'TOPSECRET' "$(cat "$T/leak.client.js")"
has "the client module still exports the reachable helper" 'isClear' "$(cat "$T/leak.client.js")"
start_server "$T/leak" 8916 URUK_CLIENT_MODULE="$T/leak.client.js" || { echo "client module fixture did not start"; cat "$T/8916.log"; exit 2; }
check 200 "the generated client module is served" "$(code http://127.0.0.1:8916/_uruk/client-module.js)"
MODULE=$(get http://127.0.0.1:8916/_uruk/client-module.js)
has "the served client module contains the reachable helper" 'isClear' "$MODULE"
lacks "the served client module excludes the server literal" 'TOPSECRET' "$MODULE"
stop_server

# ---- R12: template label calls are checked against inferred contracts ----
cat >"$T/type_bad.n" <<'EOF'
use "uruk"
"Note" { "owner" "int" "text" "str" } model
"/x/:id" h page
ret serve
h: id!
  id "Note.text" read text! show
  "<p>{double(text)}</p>"
  ret html
double: n!
  ret n loose 2 mul strict
EOF
if "$NK" --device cpu --emit-c "$T/type_bad.n" -o "$T/type_bad" >"$T/type_bad.out" 2>"$T/type_bad.err"; then
  bad "a template helper argument with the wrong type is rejected" "compiler accepted it"
elif grep -q "expected 'number'" "$T/type_bad.err"; then
  ok "a template helper argument with the wrong type is rejected"
else
  bad "a template helper argument with the wrong type is rejected" "$(cat "$T/type_bad.err")"
fi

# ---- R1: suffix-colliding model names cannot drop a scope token ----
"$NK" --device cpu -c "$HERE/tests/apps/scope_suffix/main.n" -o "$T/scope" >"$T/scope.build" 2>&1 || { echo "cannot build scope fixture"; cat "$T/scope.build"; exit 2; }
start_server "$T/scope" 8917 URUK_POOLS=default:1 URUK_OPERATOR_TOKEN=test-only-not-a-secret || { echo "scope fixture did not start"; cat "$T/8917.log"; exit 2; }
A="$T/scope.alice"; login "$A" http://127.0.0.1:8917
P=$(get -b "$A" http://127.0.0.1:8917/setup); CSRF=$(csrf_of "$P")
curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' -d '{}' -o /dev/null \
  'http://127.0.0.1:8917/_uruk/action/init?__path=/setup'
curl -s -b "$A" http://127.0.0.1:8917/x/1 >/dev/null
P=$(get -b "$A" http://127.0.0.1:8917/x/2)
JOB=$(printf '%s' "$P" | grep -o '"job":[0-9]*' | head -1 | cut -d: -f2)
[ -n "$JOB" ] && ok "the scope fixture submitted distinct jobs" || bad "the scope fixture submitted distinct jobs" "no job id"
check 200 "an operator token can inspect a job" "$(code -H 'X-Uruk-Operator: test-only-not-a-secret' "http://127.0.0.1:8917/_uruk/jobs/$JOB")"
check 401 "a job endpoint without an owner or operator token is refused" "$(code "http://127.0.0.1:8917/_uruk/jobs/$JOB")"
P=$(get -b "$A" "http://127.0.0.1:8917/show/1/$JOB")
SCOPE=$(sqlite3 "$T/8917.db" "select scope from jobs where id=$JOB;")
has "the scope merge keeps the suffix-colliding Note row" 'Note#1;' "$SCOPE"
has "the scope merge keeps the original XNote row" 'XNote#1;' "$SCOPE"
check 200 "a route with a distinct job capture remains subscribable" "$(code --max-time 1 -b "$A" "http://127.0.0.1:8917/_uruk/stream?__path=/show/1/$JOB&cursor=0")"
curl -s -N --max-time 5 -b "$A" "http://127.0.0.1:8917/_uruk/stream?__path=/show/1/$JOB&cursor=0" >"$T/scope.sse" 2>/dev/null & CURLPID=$!
sleep 0.3
P=$(get -b "$A" http://127.0.0.1:8917/transfer/1); CSRF=$(csrf_of "$P")
curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' -d '{"who":2}' -o /dev/null \
  'http://127.0.0.1:8917/_uruk/action/setOwner?__path=/transfer/1'
stop_server
lacks "the revoked stream does not publish the job result" '"result":7' "$(cat "$T/scope.sse")"

# ---- R5: the supervisor's denied syscalls carry EPERM ----
"$NK" --device cpu --emit-c "$HERE/tests/apps/supervisor/main.n" -o "$T/sup" >"$T/sup.out" 2>"$T/sup.err" || { echo "cannot emit supervisor fixture"; cat "$T/sup.err"; exit 2; }
if grep -q 'SECCOMP_RET_ERRNO | (EPERM' "$T/sup.c"; then
  ok "the supervisor seccomp filter returns EPERM for denied syscalls"
else
  bad "the supervisor seccomp filter returns EPERM for denied syscalls" "missing the EPERM return in the emitted filter"
fi

if [ $fail -eq 0 ]; then echo "review: all pass"; else echo "review: $fail FAIL"; exit 1; fi
