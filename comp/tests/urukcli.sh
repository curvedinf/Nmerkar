#!/bin/sh
# urukcli.sh — nk uruk command and callable client-module acceptance gates.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
NODE=${NODE:-node}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }

"$NK" uruk explain "$REPO/comp/tests/urukcli/app.n" >"$T/explain.out" 2>"$T/explain.err" || {
  bad "uruk explain" "$(cat "$T/explain.err")";
}
if grep -q '; uruk plan' "$T/explain.out" && grep -q '/notes/:id' "$T/explain.out" && grep -q 'isClear' "$T/explain.out"; then
  ok "uruk explain prints the build plan"
else
  bad "uruk explain output" "$(head -5 "$T/explain.out")"
fi

"$NK" uruk build "$REPO/comp/tests/urukcli/app.n" -o "$T/app" >"$T/build.out" 2>"$T/build.err" || {
  bad "uruk build" "$(cat "$T/build.err")";
}
if [ -x "$T/app" ] && [ -f "$T/app.client.js" ] && [ -f "$T/app.uruk.json" ]; then
  ok "uruk build produces a native app, client module, and deployment manifest"
else
  bad "uruk build artifacts" "missing app, client module, or deployment manifest"
fi
if grep -q '"policy":"uruk-pure"' "$T/app.uruk.json" && grep -q '/notes/:id' "$T/app.uruk.json"; then
  ok "deployment manifest records the pure policy and routes"
else
  bad "deployment manifest content" "missing policy or route"
fi
if "$NODE" --check "$T/app.client.js" >/dev/null 2>&1; then
  ok "client module parses"
else
  bad "client module syntax" "node --check failed"
fi
if MODULE="$T/app.client.js" "$NODE" -e '
const m = require(process.env.MODULE);
const keys = Object.keys(m).sort();
if (keys.join(",") !== "isClear") throw new Error("exports: " + keys.join(","));
Promise.all([m.isClear(0), m.isClear(1), m.isClear("")]).then((v) => {
  if (JSON.stringify(v) !== "[true,false,false]") throw new Error("results: " + JSON.stringify(v));
  console.log("callable helper results ok");
}).catch((e) => { console.error(e); process.exit(1); });
' >"$T/module.out" 2>"$T/module.err"; then
  ok "client module exports only reachable pure helpers and calls them"
else
  bad "client module execution" "$(cat "$T/module.err")"
fi

NK_URUK_TEST_SMOKE=1 "$NK" uruk test "$REPO/comp/tests/urukcli/app.n" >"$T/test.out" 2>"$T/test.err" || {
  bad "uruk test" "$(cat "$T/test.err")";
}
if grep -q 'uruk test: smoke pass' "$T/test.out"; then
  ok "uruk test smoke test"
else
  bad "uruk test output" "$(cat "$T/test.out" "$T/test.err")"
fi

for bad in badprivate badhelper; do
  if "$NK" uruk build "$REPO/comp/tests/urukcli/$bad.n" -o "$T/$bad" >"$T/$bad.out" 2>"$T/$bad.err"; then
    bad "$bad is rejected" "compiler accepted a non-pure client helper"
  elif [ "$bad" = badprivate ] && ! grep -q 'shared state' "$T/$bad.err"; then
    bad "$bad diagnostic" "missing shared-state error: $(cat "$T/$bad.err")"
  elif [ "$bad" = badhelper ] && ! grep -q 'server-only op' "$T/$bad.err"; then
    bad "$bad diagnostic" "missing server-op error: $(cat "$T/$bad.err")"
  else
    ok "$bad is rejected with a purity diagnostic"
  fi
done

if [ $fail -eq 0 ]; then echo "urukcli: all pass"; else echo "urukcli: $fail FAIL"; exit 1; fi
