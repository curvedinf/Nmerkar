#!/bin/sh
# strict_boundaries.sh — Uruk's implicit boundary strictness and the shared
# native/JavaScript diagnostics for coercing operations.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-strict.XXXXXX")
trap 'rm -rf "$T"' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }

reject() { # file, expected line, message fragments...
  file=$1; line=$2; shift 2
  "$NK" --diag=json --device cpu -c "$file" -o "$T/rejected" >"$T/reject.log" 2>&1
  rc=$?
  if [ $rc -eq 0 ]; then
    bad "$(basename "$file") is rejected" "compiler accepted it"
    return
  fi
  if python3 - "$T/reject.log" "$line" "$@" <<'PY'
import json, sys
lines = [x for x in open(sys.argv[1], encoding='utf-8') if x.strip()]
d = json.loads(lines[-1])
assert d['line'] == int(sys.argv[2]), (d, sys.argv[2])
for wanted in sys.argv[3:]:
    assert wanted in d['message'], (wanted, d['message'])
assert d['message'].startswith('strict:'), d
PY
  then
    ok "$(basename "$file") rejects at line $line with the expected contract diagnostic"
  else
    bad "$(basename "$file") diagnostic" "$(head -1 "$T/reject.log")"
  fi
}

reject "$HERE/tests/apps/strict/route_bad.n" 5 '`add`' "'id'"
reject "$HERE/tests/apps/strict/public_bad.n" 5 '`add`' "'id'"
reject "$HERE/tests/apps/strict/action_bad.n" 9 '`add`' "'draft'"
reject "$HERE/tests/apps/strict/worker_bad.n" 5 '`add`' "'text'"
reject "$HERE/tests/apps/strict/show_bad.n" 6 '`add`' "'n'"
reject "$HERE/tests/apps/strict/weave_bad.n" 6 '`add`' "task 'source'" "task 'consumer'"

if "$NK" --device cpu -c "$HERE/tests/apps/strict/loose_ok.n" -o "$T/loose" >"$T/loose.log" 2>&1; then
  ok "explicit loose/strict conversions pass at every Uruk boundary"
else
  bad "explicit loose/strict conversions" "$(cat "$T/loose.log")"
fi

pure_case() { # name, source body
  name=$1; body=$2
  file=$T/$name.n
  printf 'entry:\n  %s print\n  ret\n' "$body" >"$file"
  "$NK" --diag=json -c "$file" -o "$T/$name.native" >"$T/$name.native.log" 2>&1
  nrc=$?
  "$NK" --diag=json --emit-js "$file" -o "$T/$name.js" >"$T/$name.js.log" 2>&1
  jrc=$?
  if [ $nrc -eq 0 ] || [ $jrc -eq 0 ]; then
    bad "strict $name is rejected on both targets" "native rc=$nrc, JavaScript rc=$jrc"
    return
  fi
  if python3 - "$T/$name.native.log" "$T/$name.js.log" "$name" <<'PY'
import json, sys
n = json.loads([x for x in open(sys.argv[1], encoding='utf-8') if x.strip()][-1])
j = json.loads([x for x in open(sys.argv[2], encoding='utf-8') if x.strip()][-1])
assert n['line'] == j['line'] == 2, (n, j)
assert n['message'] == j['message'], (n, j)
assert f"`{sys.argv[3]}`" in n['message'], n
PY
  then
    ok "strict $name has the same source location and diagnostic on both targets"
  else
    bad "strict $name cross-target diagnostic" "$(head -1 "$T/$name.native.log") | $(head -1 "$T/$name.js.log")"
  fi
}

pure_case add '1 strict 2 add'
pure_case eq '1 strict 1 eq'
pure_case split '"a,b" strict "," split'
pure_case slice '"abc" strict 0 1 slice'
pure_case format '1 strict "%d" format'

if [ $fail -eq 0 ]; then echo "strict_boundaries: all pass"; else echo "strict_boundaries: $fail FAIL"; exit 1; fi
