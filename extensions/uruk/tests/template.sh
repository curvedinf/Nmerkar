#!/bin/sh
# template.sh — the `html` renderer: every destination a value can go to
# (text, an attribute, a text element, a raw-text element, a comment), the
# forms an expression takes, the escapes, and containment of a template
# that cannot be rendered.
#
#   sh extensions/uruk/tests/template.sh [path-to-nk]
#
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8788}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
SRV=
# KEEP=1 leaves the build, the log and the cookie jars in the temp directory
# `nk prog.n` runs the compiled program as a child: stop that child first,
# then nk. (In ASAN=1 mode the program itself is $SRV and has no child.)
stop_server() {
  [ -n "$SRV" ] || return 0
  pkill -TERM -P "$SRV" 2>/dev/null
  kill -TERM "$SRV" 2>/dev/null
}
trap 'stop_server; if [ "${KEEP:-0}" = 1 ]; then echo "kept: $T"; else rm -rf "$T"; fi' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
has() { # name, pattern, got
  case "$3" in
    *"$2"*) ok "$1" ;;
    *) bad "$1" "no '$2' in: $(printf '%s' "$3" | tr '\n' ' ' | cut -c1-170)" ;;
  esac
}
like() { # name, pattern, got
  case "$3" in
    $2) ok "$1" ;;
    *) bad "$1" "got '$(printf '%s' "$3" | tr '\n' ' ' | cut -c1-150)', want $2" ;;
  esac
}
lacks() { # name, pattern, got
  case "$3" in
    *"$2"*) bad "$1" "found '$2'" ;;
    *) ok "$1" ;;
  esac
}
get() { curl -s "$@"; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
csrf_of() { printf '%s' "$1" | sed -n 's/.*"csrf":"\([^"]*\)".*/\1/p'; }
# the host's own code, as the C compiler sees it: every diagnostic whose line
# lies inside the extension fragment (generated programs compile with -w, so
# this is the only place the fragment's warnings are visible). The path is
# not part of the match: cc prints whatever path it was given.
fragment_diagnostics() { # <c file> → the diagnostics, one per line
  START=$(grep -n '==== extension: uruk ====' "$1" | cut -d: -f1)
  END=$(grep -n '^static void uf_init_reflection' "$1" | cut -d: -f1)
  cc -O1 -Wall -Wextra -fsyntax-only "$1" 2>&1 | sed -nE 's/^.*[^0-9]([0-9]+):[0-9]+: (warning|error): (.*)$/\1 \2: \3/p' | awk -v a="$START" -v b="$END" '$1 >= a && $1 < b' | cut -d' ' -f2-
}


echo "template.sh: $BASE"
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
"$NK" --device cpu --emit-c "$HERE/tests/apps/template/main.n" -o "$T/app" >"$T/emit.log" 2>&1 || { echo "cannot emit"; cat "$T/emit.log"; exit 2; }
if command -v cc >/dev/null 2>&1; then
  fragment_diagnostics "$T/app.c" >"$T/frag.txt"
  if [ -s "$T/frag.txt" ]; then bad "the fragment compiles without a diagnostic" "$(wc -l < "$T/frag.txt" | tr -d ' ') diagnostic(s): $(head -2 "$T/frag.txt" | cut -c1-110 | tr '\n' '|')"
  else ok "the fragment compiles without a diagnostic (-Wall -Wextra)"; fi
fi
if [ "${ASAN:-0}" = 1 ]; then
  :
  cc -O0 -g -w -fsanitize=address -fno-omit-frame-pointer -o "$T/prog" "$T/app.c" -lpthread -lm -lsqlite3 || { echo "cannot build"; exit 2; }
  # with the leak detector on: the host must exit with nothing leaked
  ASAN_OPTIONS=detect_leaks=1 NK_GC_THRESHOLD=65536 URUK_PORT=$PORT "$T/prog" >"$T/log" 2>&1 &
else
  NK_GC_THRESHOLD=65536 URUK_PORT=$PORT "$NK" --device cpu "$HERE/tests/apps/template/main.n" >"$T/log" 2>&1 &
fi
SRV=$!
i=0
while [ $i -lt 300 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done
C="$T/cj"
curl -s -o /dev/null -c "$C" -d user=alice "$BASE/_uruk/login"
save() { # json → status   (the saveItem action from /t/1)
  curl -s -o /dev/null -b "$C" -H "X-Uruk-CSRF: $(csrf_of "$(get -b "$C" "$BASE/t/1")")" -H 'Content-Type: application/json' -d "$1" -w '%{http_code}' "$BASE/_uruk/action/saveItem?__path=/t/1"
}

# ---- 1. every destination ----
check 200 "the record is saved" "$(save '{"name":"Ann","n":3,"price":2.5,"ok":true,"__order":["name","n","price","ok"]}')"
P=$(get -b "$C" "$BASE/t/1")
has "text: a shown value is a span the client can find" '<h1><span data-uruk-b="0">Ann</span></h1>' "$P"
has "format_int" '<span data-uruk-b="2">3</span>' "$P"
has "to_json" '<span data-uruk-b="3">3</span>' "$P"
has "uppercase" '<span data-uruk-b="4">ANN</span>' "$P"
has "length" '<span data-uruk-b="5">3</span>' "$P"
has "format_float" '<span data-uruk-b="6">2.5</span>' "$P"
has "a conditional on a Boolean" '<span data-uruk-b="7">yes</span>' "$P"
has "a conditional on a comparison" '<span data-uruk-b="8">few</span>' "$P"
has "eq keeps its Nmerkar meaning (an integer)" '<span data-uruk-b="9">1</span>' "$P"
has "add" '<span data-uruk-b="10">4</span>' "$P"
has "an attribute with expressions, marked for the client" '<a href="/t/3?q=Ann" data-uruk-ab="href=1">link</a>' "$P"
has "a bare attribute is kept, a bound one is marked" '<input value="Ann" disabled data-uruk-ab="value=0">' "$P"
has "{{ and }} are the braces themselves" '<p>{literal} and } braces</p>' "$P"
has "a textarea holds escaped text and is marked, not wrapped" '<textarea name="n" data-uruk-t="0">Ann</textarea>' "$P"
has "an option likewise" '<option data-uruk-t="0">Ann</option>' "$P"
has "a title likewise" '<title data-uruk-t="0">Ann</title>' "$P"
has "a script keeps its braces" '<script>if (1 < 2) { window.__templateRaw = 1; }</script>' "$P"
has "a comment keeps its braces" '<!-- {comment} -->' "$P"
has "the form's binding is data" '<form data-uruk-ev="[[&quot;submit&quot;,&quot;saveItem&quot;]]">' "$P"
has "an explicit call binds by the action's name, with its arguments (a single-quoted attribute, as the template is a string)" '<button data-uruk-ev="[[&quot;click&quot;,&quot;saveItem(name, n, price, ok)&quot;]]">Put explicitly</button>' "$P"
has "the data block keeps the types (int, float, bool, str)" '"bindings":{"name":{"v":"Ann"},"n":{"v":3},"price":{"v":2.5},"ok":{"v":true}}' "$P"
has "the expression table is in first-use order" '"exprs":["name","n","format_int(n)","to_json(n)","uppercase(name)","length(name)","format_float(price)","ok ? '"'"'yes'"'"' : '"'"'no'"'"'","gt(n, 3) ? '"'"'many'"'"' : '"'"'few'"'"'","eq(n, 3)","add(n, 1)"]' "$P"

# ---- 2. the values at their emptiest ----
check 200 "a record can be emptied" "$(save '{"name":"","n":0,"price":0,"ok":false,"__order":["name","n","price","ok"]}')"
P=$(get -b "$C" "$BASE/t/1")
has "an empty string renders as nothing" '<h1><span data-uruk-b="0"></span></h1>' "$P"
has "a false conditional" '<span data-uruk-b="7">no</span>' "$P"
has "eq of unequal values" '<span data-uruk-b="9">0</span>' "$P"

# ---- 3. a value is encoded for its destination ----
HOSTILE='<b>x</b></script><script>alert(1)</script>'
check 200 "a value with markup is saved" "$(save "{\"name\":\"$HOSTILE\",\"n\":3,\"price\":2.5,\"ok\":true,\"__order\":[\"name\",\"n\",\"price\",\"ok\"]}")"
P=$(get -b "$C" "$BASE/e/1")
ESC='&lt;b&gt;x&lt;/b&gt;&lt;/script&gt;&lt;script&gt;alert(1)&lt;/script&gt;'
has "in text" "<span data-uruk-b=\"0\">$ESC</span>" "$P"
has "in a text element" "<textarea name=\"x\" data-uruk-t=\"0\">$ESC</textarea>" "$P"
has "in an attribute" "href=\"?q=$ESC\"" "$P"
lacks "the markup itself never reaches the page as markup" "$HOSTILE" "$P"
has "the data block escapes < so a value cannot close it" '"name":{"v":"\u003cb>x\u003c/b>\u003c/script>\u003cscript>alert(1)\u003c/script>"}' "$P"

# Invalid template contracts are compile-time diagnostics, covered by
# template_invalid.sh rather than by requests to this valid fixture.
# an action handler that fails outright: the page that invoked it says so
# without the message, which goes to the log
R=$(curl -s -b "$C" -H "X-Uruk-CSRF: $(csrf_of "$(get -b "$C" "$BASE/b")")" -H 'Content-Type: application/json' -d '{}' -w ' [%{http_code}]' "$BASE/_uruk/action/boom?__path=/b")
check '{"ok":false,"error":"the action failed (its message is in the server log)"} [500]' "a failing action handler answers 500 without its message" "$R"
has "…which the log keeps" "action boom failed with 500: DIV: division by zero" "$(grep 'action boom' "$T/log" | tail -1)"
# …in a page, and in a JSON endpoint: the same rule, each in its own shape
R=$(curl -s -b "$C" -w ' [%{http_code}]' "$BASE/d")
like "a page handler that dies in a runtime op answers 500 without its message" '500 Internal Server Error*the page handler failed (its message is in the server log)*[[]500]' "$R"
has "…which the log keeps" "handler main:diepage failed /d with 500: DIV: division by zero" "$(grep 'main:diepage' "$T/log" | tail -1)"
R=$(curl -s -b "$C" -w ' [%{http_code}]' "$BASE/dapi")
check '{"ok":false,"error":"the handler failed"} [500]' "an endpoint handler likewise" "$R"
has "…and its message too" "handler main:dieapi failed /dapi with 500: REM: division by zero" "$(grep 'main:dieapi' "$T/log" | tail -1)"
check 200 "…and the server serves on" "$(code "$BASE/_uruk/me")"

# ---- 4. schema-directed form decoding at the host ----
FORM_CSRF=$(csrf_of "$(get -b "$C" "$BASE/t/1")")
FORM_R=$(curl -s -b "$C" -H "X-Uruk-CSRF: $FORM_CSRF" -H 'Content-Type: application/x-www-form-urlencoded' \
  --data 'name=Ann&n=4&price=2.75&ok=on' -w ' [%{http_code}]' \
  "$BASE/_uruk/action/saveItem?__path=/t/1")
has "a URL-encoded numeric and Boolean form is decoded by the host" '"ok":true' "$FORM_R"
check 200 "the decoded form action commits" "$(printf '%s' "$FORM_R" | sed -n 's/.* \[\([0-9]*\)\]/\1/p')"
P=$(get -b "$C" "$BASE/t/1")
has "the decoded integer reaches the model" '<span data-uruk-b="1">4</span>' "$P"
has "the decoded float reaches the model" '<span data-uruk-b="6">2.75</span>' "$P"
has "the decoded Boolean reaches the model" '<span data-uruk-b="7">yes</span>' "$P"
BAD_FORM=$(curl -s -b "$C" -H "X-Uruk-CSRF: $FORM_CSRF" -H 'Content-Type: application/x-www-form-urlencoded' \
  --data 'name=Changed&n=bad&price=2.75&ok=on' -w ' [%{http_code}]' \
  "$BASE/_uruk/action/saveItem?__path=/t/1")
check 400 "a malformed URL-encoded integer is refused" "$(printf '%s' "$BAD_FORM" | sed -n 's/.* \[\([0-9]*\)\]/\1/p')"
P=$(get -b "$C" "$BASE/t/1")
has "a refused form does not write another field" '<h1><span data-uruk-b="0">Ann</span></h1>' "$P"
BAD_JSON=$(curl -s -b "$C" -H "X-Uruk-CSRF: $FORM_CSRF" -H 'Content-Type: application/json' \
  --data '{"name":"Ann","n":"bad","price":2.75,"ok":true,"__order":["name","n","price","ok"]}' -w ' [%{http_code}]' \
  "$BASE/_uruk/action/saveItem?__path=/t/1")
check 400 "a numeric string in a typed JSON payload is still refused" "$(printf '%s' "$BAD_JSON" | sed -n 's/.* \[\([0-9]*\)\]/\1/p')"

stop_server
wait $SRV 2>/dev/null
SRV=
if grep -q 'signal 11\|AddressSanitizer\|Segmentation\|failed in the host' "$T/log"; then
  bad "server log" "$(grep -m1 'signal 11\|AddressSanitizer\|Segmentation\|failed in the host' "$T/log" | cut -c1-160)"
else
  ok "server log clean"
fi
if [ "${ASAN:-0}" = 1 ]; then
  if grep -q 'SUMMARY: AddressSanitizer' "$T/log"; then bad "the host exits with nothing leaked" "$(grep -m1 'SUMMARY: AddressSanitizer' "$T/log" | cut -c1-120)"
  else ok "the host exits with nothing leaked (LeakSanitizer, after every request above)"; fi
fi
if [ $fail -eq 0 ]; then echo "template: all pass"; else echo "template: $fail FAIL"; exit 1; fi
