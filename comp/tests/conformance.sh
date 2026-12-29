#!/bin/sh
# conformance.sh — per-op conformance across the two runtimes.
#
#   sh comp/tests/conformance.sh [--update] [path-to-nk]
#
# Every case in comp/tests/conformance.tsv is a program body; the harness
# appends `print` and `ret` and runs it on the native target and on the
# JavaScript target (`--emit-js`, run under node). An `out` case must exit 0
# and print the expected line; a `die` case must exit non-zero with the
# expected text somewhere in stderr. On top of the table, both targets must
# agree exactly (rc, stdout, stderr) — this is the per-op counterpart of the
# whole-program parity suite: a JS/native divergence names the op.
#
#   --update   rewrite the expected column of `out` cases from the native
#              target (review the diff: the table is the spec of record)
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
TSV="$REPO/comp/tests/conformance.tsv"
UPDATE=0
NK=""
while [ $# -gt 0 ]; do
    case "$1" in
        --update) UPDATE=1 ;;
        -h|--help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) echo "conformance: unknown option $1"; exit 2 ;;
        *) NK="$1" ;;
    esac
    shift
done
[ -n "$NK" ] || NK="$REPO/comp/target/release/nk"
[ -x "$NK" ] || { echo "conformance: no nk binary (build comp/ or pass a path)"; exit 2; }
NODE=1
command -v node >/dev/null 2>&1 || NODE=0

[ -f "$TSV" ] || { echo "conformance: missing $TSV"; exit 2; }

# the fixture extensions (comp/tests/exts/*/): rows that `use "fixture"` or
# "fixture2" resolve them through the search path
NKEXTPATH="$REPO/comp/tests/exts${NKEXTPATH:+:$NKEXTPATH}"
export NKEXTPATH

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
pass=0; fail=0; updated="$T/updated.tsv"
: > "$updated"

# one tab
TAB=$(printf '\t')

n=0
while IFS="$TAB" read -r body kind expect <&3; do
    case "$body" in ''|'#'*) printf '%s\n' "$body${kind:+$TAB$kind}${expect:+$TAB$expect}" >> "$updated"; continue ;; esac
    n=$((n + 1))
    # children never see the table: it rides on fd 3, they get /dev/null
    # `print` gets its own line: on the body's last line it could become the
    # operand of a label's `ret` and run inside that label instead of main
    printf '%b\nprint\nret\n' "$body" > "$T/case.n"
    "$NK" --device cpu "$T/case.n" > "$T/n.out" 2> "$T/n.err" </dev/null; nrc=$?
    js="skipped"
    if [ $NODE -eq 1 ]; then
        if "$NK" --emit-js --device cpu "$T/case.n" -o "$T/case" >/dev/null 2>&1 </dev/null && [ -f "$T/case.js" ]; then
            node "$T/case.js" > "$T/j.out" 2> "$T/j.err" </dev/null; jrc=$?
            js="ok"
            if [ "$kind" = die-any ]; then
                : # both must die; the messages are allowed to differ
            elif [ "$jrc" != "$nrc" ] || ! cmp -s "$T/n.out" "$T/j.out" || ! cmp -s "$T/n.err" "$T/j.err"; then
                echo "FAIL  #$n native/JS disagree: $(printf '%b' "$body" | head -1 | cut -c1-70)"
                echo "        native rc=$nrc out=$(head -c 90 "$T/n.out" | tr '\n' '|') err=$(head -c 90 "$T/n.err" | tr '\n' '|')"
                echo "        js     rc=$jrc out=$(head -c 90 "$T/j.out" | tr '\n' '|') err=$(head -c 90 "$T/j.err" | tr '\n' '|')"
                fail=$((fail + 1))
                printf '%s%s%s%s%s\n' "$body" "$TAB" "$kind" "$TAB" "$expect" >> "$updated"
                continue
            fi
        else
            echo "FAIL  #$n the JavaScript target rejected the program: $(printf '%b' "$body" | head -1 | cut -c1-70)"
            fail=$((fail + 1)); printf '%s%s%s%s%s\n' "$body" "$TAB" "$kind" "$TAB" "$expect" >> "$updated"; continue
        fi
    fi
   nout=$(head -n 1 "$T/case.n" >/dev/null; cat "$T/n.out")
    case "$kind" in
        out)
            got=$(printf '%s' "$nout" | sed -e 's/[[:space:]]*$//')
            if [ $UPDATE -eq 1 ]; then expect="$got"; fi
            if [ "$nrc" = 0 ] && [ -s "$T/n.err" ] && [ "$(wc -l < "$T/n.err")" != 0 ]; then ok=0; why="native wrote to stderr: $(head -c 80 "$T/n.err")"
            elif [ "$nrc" != 0 ]; then ok=0; why="native rc=$nrc: $(head -c 90 "$T/n.err")"
            elif [ "$got" = "$(printf '%s' "$expect" | sed -e 's/[[:space:]]*$//')" ]; then ok=1; why=""
            else ok=0; why="got '$got' want '$expect'"; fi ;;
        die|die-any)
            if [ "$nrc" = 0 ]; then ok=0; why="expected a runtime error, got rc=0 and '$(printf '%s' "$nout" | head -c 60)'"
            elif grep -qF -- "$expect" "$T/n.err"; then ok=1; why=""
            else ok=0; why="stderr lacks '$expect': $(head -c 110 "$T/n.err")"; fi ;;
        *) ok=0; why="bad case kind '$kind' (out|die|die-any)" ;;
        *) ok=0; why="bad case kind '$kind' (out|die)" ;;
    esac
    printf '%s%s%s%s%s\n' "$body" "$TAB" "$kind" "$TAB" "$expect" >> "$updated"
    if [ $ok -eq 1 ]; then pass=$((pass + 1)); else
        echo "FAIL  #$n $(printf '%b' "$body" | head -1 | cut -c1-70) — $why"; fail=$((fail + 1)); fi
done 3< "$TSV"

if [ $UPDATE -eq 1 ]; then cp "$updated" "$TSV"; fi
if [ $fail -eq 0 ]; then
    echo "conformance: all $pass pass ($n cases, native$( [ $NODE -eq 1 ] && echo ' = JS'))"
else
    echo "conformance: $fail FAIL of $n"; exit 1
fi
