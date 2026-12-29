#!/bin/sh
# emit_snapshot.sh — the compiler-output oracle, for both halves of the compiler.
#
# Emits C (--emit-c) and JS (--emit-js) for every parity-corpus program and
# compares SHA-256 digests with comp/tests/emit_snapshots.sha. With --ir it
# does the same for the front end: `nk --dump-ir=all` (the program image after
# every whole-program pass) against comp/tests/ir_snapshots.sha.
#
#   bash comp/tests/emit_snapshot.sh [--ir] [--update] [--repeat N] [path-to-nk]
#
#   default     check: every digest must match the committed snapshot file
#   --ir        the front end's image instead of the backends' output
#   --update    rewrite the snapshot file (after an INTENDED change; say why
#               in the commit)
#   --repeat N  emit each program N times (default 3); any run-to-run
#               difference fails first — output must be deterministic, so
#               hash-map iteration order may never leak into emitted text
#
# Always --device cpu: glslc/Vulkan presence must not change the output.
# neg_*.n fixtures must be rejected on every path.
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
MODE=emit
SNAP="$REPO/comp/tests/emit_snapshots.sha"
KINDS="c j"
UPDATE=0
REPEAT=3
NK=""
while [ $# -gt 0 ]; do
    case "$1" in
        --ir) MODE=ir; SNAP="$REPO/comp/tests/ir_snapshots.sha"; KINDS=ir ;;
        --update) UPDATE=1 ;;
        --repeat) shift; REPEAT=$1 ;;
        -h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) echo "emit_snapshot: unknown option $1 (see --help)"; exit 2 ;;
        *) NK="$1" ;;
    esac
    shift
done
[ -n "$NK" ] || { NK="$REPO/comp/target/release/nk"; command -v nk >/dev/null 2>&1 && [ ! -x "$NK" ] && NK=nk; }
[ -x "$NK" ] || { echo "emit_snapshot: no nk binary (build comp/ or pass a path)"; exit 2; }
case "$REPEAT" in ''|*[!0-9]*|0) echo "emit_snapshot: --repeat needs a positive integer"; exit 2 ;; esac

if command -v sha256sum >/dev/null 2>&1; then
    sha() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

# The corpus is the JS parity runner's (web/tests/run_js.cjs SPECS): the
# compiler feature gates, the single-file examples, the benchmark programs,
# plus this repo's web micro-gates and dense-encoding examples. Multi-TU
# fixtures (examples/mtu, examples/dirtest) are not single-input programs.
CORPUS=$(cd "$REPO" && ls comp/tests/t*_*.n web/tests/[0-9a-z]*.n \
    examples/*.n examples/*.nd examples/text/*.n \
    examples/gnu/cat.n examples/gnu/head.n examples/gnu/nl.n \
    examples/gnu/cksum.n examples/gnu/tee.n examples/gnu/base64.n \
    $(find bench/src -name '*.n' -not -path '*/_gpu/*' | sort) 2>/dev/null \
    | grep -v '/neg_' | sort)
NEG=$(cd "$REPO" && ls web/tests/neg_*.n 2>/dev/null | sort)

flags_for() {
    case "$1" in
        comp/tests/t13_compute.n) echo "--gc-threshold 200000000" ;;
    esac
}

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
NEW="$T/new.sha"
: > "$NEW"
bad=0

emit() { # emit <c|j|ir> <file> <out>
    if [ "$1" = ir ]; then
        "$NK" --dump-ir=all --device cpu "$REPO/$2" > "$3" 2>"$3.err"
    elif [ "$1" = c ]; then
        "$NK" --emit-c --device cpu $(flags_for "$2") "$REPO/$2" > "$3" 2>"$3.err"
    else
        "$NK" --emit-js --device cpu $(flags_for "$2") "$REPO/$2" > "$3" 2>"$3.err"
    fi
}

for f in $CORPUS; do
    for kind in $KINDS; do
        emit "$kind" "$f" "$T/out.$kind"
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "FAIL  $f ($kind): emit rc=$rc: $(head -c 200 "$T/out.$kind.err")"
            bad=$((bad + 1))
            continue
        fi
        want=$(sha "$T/out.$kind")
        k=1
        while [ $k -lt $REPEAT ]; do
            emit "$kind" "$f" "$T/again.$kind"
            got=$(sha "$T/again.$kind")
            if [ "$got" != "$want" ]; then
                echo "NONDETERMINISTIC  $f ($kind): runs $k and $((k + 1)) differ"
                bad=$((bad + 1))
                break
            fi
            k=$((k + 1))
        done
        echo "$want $kind $f" >> "$NEW"
    done
done

for f in $NEG; do
    for kind in $KINDS; do
        emit "$kind" "$f" "$T/out.$kind"
        if [ $? -eq 0 ]; then
            echo "FAIL  $f ($kind): rejected fixture compiled"
            bad=$((bad + 1))
        fi
    done
done

sort -k3 "$NEW" > "$T/sorted.sha"
if [ $UPDATE -eq 1 ]; then
    cp "$T/sorted.sha" "$SNAP"
    echo "emit_snapshot: wrote $(wc -l < "$SNAP" | tr -d ' ') digests to ${SNAP#"$REPO/"}"
    [ $bad -eq 0 ]
    exit $?
fi
if [ ! -f "$SNAP" ]; then
    echo "emit_snapshot: no snapshot file; run with --update once and commit it"
    exit 2
fi
if ! diff -u "$SNAP" "$T/sorted.sha" > "$T/diff.txt"; then
    echo "emit_snapshot: emitted output differs from the snapshot (intended? re-run with --update):"
    grep -E '^[-+][0-9a-f]{64} ' "$T/diff.txt" | awk '{print "  " $2 " " $3}' | head -40
    bad=$((bad + 1))
fi
if [ $bad -eq 0 ]; then
    echo "emit_snapshot: ok — $(wc -l < "$SNAP" | tr -d ' ') outputs match, deterministic over $REPEAT runs, $(echo "$NEG" | wc -w | tr -d ' ') rejected fixtures"
else
    echo "emit_snapshot: $bad problem(s)"
fi
[ $bad -eq 0 ]
