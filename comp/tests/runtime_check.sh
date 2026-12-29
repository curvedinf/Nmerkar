#!/bin/sh
# runtime_check.sh — the two runtimes, checked as real source files.
#
#   sh comp/tests/runtime_check.sh
#
#   C:  comp/runtime/c/selftest.c compiles the 37 embedded fragments (via the
#       prelude.c wrapper) into one real translation unit under
#       -Wall -Wextra -Werror and runs the runtime's unit tests (numeric
#       coercion, equality, truthiness, the hash, sort, split, maps);
#       nk_run, which generated code defines, is stubbed.
#   JS: comp/runtime/js/runtime.js must parse under `node --check` and pass its
#       unit tests (web/tests/runtime.test.cjs, run under `node --test`).
#
# Both are fast (no code generation); run after editing either runtime.
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
C="$REPO/comp/runtime/c"
JS="$REPO/comp/runtime/js/runtime.js"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0

cat > "$T/tu.c" <<'EOF'
#include "prelude.c"
/* defined by generated code; the runtime alone only needs the symbol */
void nk_run(Ctx*cx,long pc){(void)cx;(void)pc;}
EOF
# the runtime's own unit tests: compiled as a real translation unit (stricter
# than the syntax-only pass: it sees codegen warnings such as uninitialized
# reads), then run
if cc -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-unused-function -I "$C" -o "$T/selftest" "$C/selftest.c" 2>"$T/st.err" \
    && "$T/selftest" 2>"$T/st.out"; then
    echo "ok    C runtime selftest: $(tail -n 1 "$T/st.out")"
else
    echo "FAIL  C runtime selftest:"; sed 's/^/      /' "$T/st.err" "$T/st.out" | head -40; fail=1
fi

if cc -std=gnu11 -fsyntax-only -Wall -Wextra -Werror -I "$C" "$T/tu.c" 2>"$T/cc.err"; then
    echo "ok    C runtime: $(ls "$C"/*.inc | wc -l | tr -d ' ') fragments compile under -Wall -Wextra -Werror"
else
    echo "FAIL  C runtime:"; sed 's/^/      /' "$T/cc.err" | head -40; fail=1
fi

if command -v node >/dev/null 2>&1; then
    if node --check "$JS" 2>"$T/node.err" && node --test "$REPO/web/tests/runtime.test.cjs" >"$T/nt.out" 2>&1; then
        echo "ok    JS runtime: node --check + $(grep -E '^ℹ pass' "$T/nt.out" | sed 's/ℹ pass //; s/ //g') unit test(s) under node --test"
    else
        echo "FAIL  JS runtime:"; sed 's/^/      /' "$T/node.err" "$T/nt.out" 2>/dev/null | grep -vE '^\s+at |^\s*$' | head -30; fail=1
    fi
else
    echo "skip  JS runtime: node not installed"
fi

if [ $fail -eq 0 ]; then echo "runtime check: all pass"; else echo "runtime check: FAILURES"; exit 1; fi
