#!/bin/sh
# urukplan.sh — the Uruk build-plan gate (comp/src/front/uruk.rs, milestone
# 5's first half of Nmerkar-Uruk.md).
#
#   sh comp/tests/urukplan.sh [path-to-nk]
#
# 1. a clean uruk program: the plan is recorded (--dump-ir=uruk), the label
#    table is emitted (--emit-c) and the whole program still compiles and
#    links through cc — the table's address-of-label entries are real C.
# 2. the structural rejections: each bad fixture fails the build with the
#    host's own rule (route conflicts, captures over the handler's arity, a
#    bad model schema, one event bound twice, handler-side ops in the
#    top-level flow).
# 3. the IR-image invariant the snapshot corpus depends on: an ordinary
#    program's --dump-ir=all keeps exactly the five sections it always had
#    (the uruk pass prints nothing for a program that uses no uruk op),
#    while the uruk program gains the sixth.
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
[ -x "$NK" ] || { echo "urukplan: no nk binary (build comp/ or pass a path)"; exit 2; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
HERE=$REPO/comp/tests/urukplan
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }

# ---- 1. the clean program ----
"$NK" --dump-ir=uruk "$HERE/good.n" >"$T/plan" 2>"$T/plan.err"
rc=$?
if [ $rc -ne 0 ]; then
  bad "the clean uruk program compiles" "rc=$rc: $(head -c 200 "$T/plan.err")"
else
  for want in \
    '; uruk plan' \
    '  Note {owner:int, text:str} L7 F0' \
    '  /notes/:id -> good:editor page public=0 captures=[id] L9 F0' \
    '  / -> good:home page public=1 captures=[] L11 F0' \
    '  updateText = good:updateText comp=' \
    '  event submit -> updateText args=[]' \
    "  event click -> updateText args=[\"''\"]" \
    '  Note.text comp=' \
    '; uruk labels (bare pc arity label)' \
    '  isClear ' \
  ; do
    case $(cat "$T/plan") in
      *"$want"*) ok "the plan records: $want" ;;
      *) bad "the plan records: $want" "not in: $(cat "$T/plan")" ;;
    esac
  done
  # the template contract holds: no findings on the clean program
  case $(cat "$T/plan") in
    *finding:*) bad "the clean program has no findings" "$(grep 'finding:' "$T/plan" | head -2)" ;;
    *) ok "the clean program has no findings" ;;
  esac
fi

# the label table in the emitted C, and the whole program through cc
"$NK" --emit-c "$HERE/good.n" >"$T/good.c" 2>"$T/good.err" || { bad "--emit-c" "$(cat "$T/good.err")"; }
TABLE=$(grep -c 'uf_uruk_ltab_v\[\] =' "$T/good.c" 2>/dev/null || true)
[ "$TABLE" = 1 ] && ok "the emitted C carries one label table" || bad "the emitted C carries one label table" "found $TABLE"
case $(cat "$T/good.c") in
  *'uf_uruk_ltab_v[] = {{"editor",&&L_'*',"good:editor"}'*) ok "the table maps the bare name to its code address and arity" ;;
  *) bad "the table maps the bare name to its code address and arity" "no editor entry" ;;
esac
if command -v cc >/dev/null 2>&1; then
  if "$NK" -c "$HERE/good.n" -o "$T/good.bin" >"$T/cc.err" 2>&1; then
    ok "the program with the table compiles and links (cc)"
  else
    bad "the program with the table compiles and links (cc)" "$(head -c 200 "$T/cc.err")"
  fi
fi

# ---- 2. the rejections ----
reject() { # <name> <file> <message>
  out=$("$NK" -c "$HERE/$2" -o "$T/$2.bin" 2>&1)
  rc=$?
  if [ $rc -eq 1 ] && [ "$out" = "$3" ]; then
    ok "$1"
  else
    bad "$1" "rc=$rc, got '$out', want '$3'"
  fi
}
reject "conflicting routes are rejected" bad_route.n \
  "uruk: route '/notes/:id' conflicts with '/notes/:id' (bad_route:editor and bad_route:other both handle it)"
reject "a bad model field type is rejected" bad_model.n \
  "uruk: model Note: field 'text' has unknown type 'string' (int, str, float, bool)"
reject "captures over the handler's arity are rejected" bad_capture.n \
  "uruk: route '/notes/:kind/:id' captures 2 segment(s) but handler bad_capture:editor declares 1 parameter(s)"
reject "one event bound twice is rejected" bad_event.n \
  "uruk: the element <button> binds click twice — declare each event once per element"
reject "handler-side ops in the top-level flow are rejected" bad_topflow.n \
  "uruk: show: only inside a handler"

# ---- 3. the IR-image invariant ----
sections() { grep -c '^; == after ' "$1"; }
"$NK" --dump-ir=all "$REPO/comp/tests/t01_basic.n" >"$T/plain.ir" 2>/dev/null
P=$(sections "$T/plain.ir")
"$NK" --dump-ir=all "$HERE/good.n" >"$T/uruk.ir" 2>/dev/null
U=$(sections "$T/uruk.ir")
if [ "$P" = 5 ] && [ "$U" = 6 ]; then
  ok "an ordinary program keeps its five IR sections; a uruk program gains the sixth"
else
  bad "the IR-image invariant" "plain=$P (want 5), uruk=$U (want 6)"
fi

if [ $fail -eq 0 ]; then
  echo "urukplan: all pass"
else
  echo "urukplan: $fail problem(s)"
fi
[ $fail -eq 0 ]
