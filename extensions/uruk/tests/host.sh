#!/bin/sh
# host.sh — the Uruk host end to end: build the notes example, serve it on
# a private port, and check the rules Nmerkar-Uruk.md states for a page, an
# action and a JSON endpoint.
#
#   sh extensions/uruk/tests/host.sh [path-to-nk]
#
# The server runs with a tiny collector threshold, so a collection follows
# nearly every request: what the store keeps must survive them. With ASAN=1
# the program is built with the address sanitizer instead of run directly.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8787}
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
like() { # name, pattern, got
  case "$3" in
    $2) ok "$1" ;;
    *) bad "$1" "'$(printf '%s' "$3" | tr '\n' ' ' | cut -c1-150)', want $2" ;;
  esac
}
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }            # the status
stream_code() { curl -s -o /dev/null --max-time 1 -w '%{http_code}' "$@"; }
get() { curl -s "$@"; }                                             # the body
act() { # jar, csrf, json, page-path → "body [status]" (the updateText action)
  curl -s -b "$1" -H "X-Uruk-CSRF: $2" -H 'Content-Type: application/json' -d "$3" -w ' [%{http_code}]' \
    "$BASE/_uruk/action/updateText?__path=$4"
}
committed() { printf '%s' "$1" | cut -c1-23; }                      # the head of a committed action's answer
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

login() { curl -s -o /dev/null -c "$1" -d "user=$2" "$BASE/_uruk/login"; }

echo "host.sh: $NK"
echo "host.sh: $BASE"

# ---- 0. the host's own code: not one compiler diagnostic in the fragment ----
"$NK" --device cpu --emit-c "$HERE/examples/notes/main.n" -o "$T/notes" >"$T/emit.log" 2>&1 || { echo "cannot emit"; cat "$T/emit.log"; exit 2; }
if command -v cc >/dev/null 2>&1; then
  fragment_diagnostics "$T/notes.c" >"$T/frag.txt"
  if [ -s "$T/frag.txt" ]; then
    bad "the fragment compiles without a diagnostic" "$(wc -l < "$T/frag.txt" | tr -d ' ') diagnostic(s): $(head -2 "$T/frag.txt" | cut -c1-110 | tr '\n' '|')"
  else
    ok "the fragment compiles without a diagnostic (-Wall -Wextra)"
  fi
fi

# ---- the server ----
if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.3; fi
if [ "${ASAN:-0}" = 1 ]; then
  cc -O0 -g -w -fsanitize=address -fno-omit-frame-pointer -o "$T/prog" "$T/notes.c" -lpthread -lm -lsqlite3 || { echo "cannot build"; exit 2; }
  # with the leak detector on: the host must exit with nothing leaked
  ASAN_OPTIONS=detect_leaks=1 NK_GC_THRESHOLD=65536 URUK_PORT=$PORT "$T/prog" >"$T/log" 2>&1 &
else
  NK_GC_THRESHOLD=65536 URUK_PORT=$PORT "$NK" --device cpu "$HERE/examples/notes/main.n" >"$T/log" 2>&1 &
fi
SRV=$!
i=0
while [ $i -lt 300 ]; do
  curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && break
  i=$((i + 1)); sleep 0.1
done

A="$T/alice"; A2="$T/alice2"; B="$T/bob"; C="$T/carol"
COMMITTED='{"ok":true,"changed":1,'

# ---- 1. authentication ----
check 401 "an anonymous page answers the sign-in page (401)" "$(code "$BASE/notes/1")"
has "the 401 body is the sign-in form, returning to the page asked for" '<form method="post" action="/_uruk/login?next=%2Fnotes%2F1">' "$(get "$BASE/notes/1")"
check '{"ok":false,"error":"sign in first"} [401]' "an anonymous JSON endpoint answers 401 JSON" "$(get -w ' [%{http_code}]' "$BASE/api/notes/1")"
check 200 "a public page answers an anonymous visitor" "$(code "$BASE/")"
check 303 "sign in redirects" "$(code -c "$A" -d user=alice "$BASE/_uruk/login")"
check '{"id":1,"name":"alice"}' "me is the principal" "$(get -b "$A" "$BASE/_uruk/me")"
check 401 "an unknown user is refused" "$(code -d user=nobody "$BASE/_uruk/login")"
check '{"ok":false,"error":"unknown user"} [401]' "…with the reason, as JSON when asked" "$(get -H 'Accept: application/json' -w ' [%{http_code}]' -d user=nobody "$BASE/_uruk/login")"
WHO=$(get -b "$A" "$BASE/api/me")
has "me inside a handler supplies the principal's id" '"id":1' "$WHO"
has "me inside a handler supplies the principal's name" '"name":"alice"' "$WHO"
login "$B" bob

# ---- 2. the page ----
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
has "a bound textarea is a textarea holding its text (no element inside it)" '<textarea name="draft" data-uruk-t="0">' "$PAGE"
lacks "no interpolation span inside the textarea" '<textarea name="draft"><span' "$PAGE"
has "the form's submit is an event binding, written as data" 'data-uruk-ev="[[&quot;submit&quot;,&quot;updateText&quot;]]"' "$PAGE"
has "an explicit call in the form is data too (its quotes encoded for the attribute)" '<button data-uruk-ev="[[&quot;click&quot;,&quot;updateText(&#39;&#39;)&quot;]]">Clear</button>' "$PAGE"
lacks "no inline event handler reaches the page" 'onsubmit' "$(printf '%s' "$PAGE" | tr 'A-Z' 'a-z')"
has "the data block carries the page path" '"path":"/notes/1"' "$PAGE"
has "the data block carries the CSRF token" "\"csrf\":\"$CSRF\"" "$PAGE"
has "the data block carries the shown values" '"bindings":{"text":{"v":' "$PAGE"
has "the data block carries the actions the page exposes" '"actions":["updateText"]' "$PAGE"
has "the page loads the browser runtime" '<script src="/_uruk/client.js"></script>' "$PAGE"
INLINE=$(printf '%s' "$PAGE" | grep -o '<script[ >][^>]*>' | grep -v 'src=' | grep -v 'application/json' | wc -l)
check 0 "the page needs no executable inline script" "$INLINE"
has "responses are not sniffable" 'X-Content-Type-Options: nosniff' "$(curl -s -I -b "$A" "$BASE/notes/1" | tr -d '\r')"
has "pages are not cached" 'Cache-Control: no-store' "$(curl -s -I -b "$A" "$BASE/notes/1" | tr -d '\r')"
check 200 "the browser runtime is served" "$(code "$BASE/_uruk/client.js")"

# ---- 3. nothing a client sends can end the server ----
check '{"ok":false,"error":"JSON: object key must be a string"} [400]' "malformed JSON in an action body is the request's failure (400)" "$(act "$A" "$CSRF" '{"draft":"a",' /notes/1)"
check 400 "a sign-in body of the wrong type is refused" "$(code -H 'Content-Type: text/plain' -d 'x' "$BASE/_uruk/login")"
check 400 "a chunked request is refused" "$(code -H 'Transfer-Encoding: chunked' -d 'x' "$BASE/_uruk/login")"
check 200 "…and the server serves on" "$(code -b "$A" "$BASE/notes/1")"

# ---- 4. an action is authenticated, same-origin, and exposed by its page ----
check '{"ok":false,"error":"sign in first"} [401]' "an anonymous action answers 401" "$(get -w ' [%{http_code}]' -H 'Content-Type: application/json' -d '{"draft":"x"}' "$BASE/_uruk/action/updateText?__path=/notes/1")"
check '{"ok":false,"error":"bad CSRF token"} [403]' "an action without the CSRF token answers 403" "$(get -b "$A" -w ' [%{http_code}]' -H 'Content-Type: application/json' -d '{"draft":"x"}' "$BASE/_uruk/action/updateText?__path=/notes/1")"
CSRFB=$(csrf_of "$(get -b "$B" "$BASE/notes/2")")
check '{"ok":false,"error":"bad CSRF token"} [403]' "an action with another session's token answers 403" "$(act "$A" "$CSRFB" '{"draft":"x"}' /notes/1)"
check '{"ok":false,"error":"cross-origin request refused"} [403]' "a cross-origin action answers 403" "$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Origin: http://evil.example' -H 'Content-Type: application/json' -d '{"draft":"x"}' -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=/notes/1")"
check '{"ok":false,"error":"no action '"'"'nope'"'"'"} [404]' "an unknown action answers 404" "$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' -d '{}' -w ' [%{http_code}]' "$BASE/_uruk/action/nope?__path=/notes/1")"
check '{"ok":false,"error":"the action was not invoked from a page"} [400]' "an action names the page it was invoked from" "$(curl -s -b "$A" -H "X-Uruk-CSRF: $CSRF" -H 'Content-Type: application/json' -d '{"draft":"x"}' -w ' [%{http_code}]' "$BASE/_uruk/action/updateText")"
check '{"ok":false,"error":"an action is a POST"} [405]' "an action is a POST" "$(get -b "$A" -w ' [%{http_code}]' "$BASE/_uruk/action/updateText?__path=/notes/1")"
check '{"ok":false,"error":"'"'"'updateText'"'"' is not an action of /"} [403]' "an action is invoked only from a page that exposes it" "$(act "$A" "$CSRF" '{"draft":"x"}' /)"

# ---- 5. the browser arguments are validated before anything is written ----
check '{"ok":false,"error":"action '"'"'updateText'"'"' takes 1 browser argument(s), got 0"} [400]' "a missing argument answers 400" "$(act "$A" "$CSRF" '{}' /notes/1)"
check '{"ok":false,"error":"action '"'"'updateText'"'"' takes 1 browser argument(s), got 2"} [400]' "an extra argument answers 400" "$(act "$A" "$CSRF" '{"draft":"a","other":1}' /notes/1)"
check '{"ok":false,"error":"write Note.text: expected str, got int"} [400]' "a numeric draft is refused before the write" "$(act "$A" "$CSRF" '{"draft":5}' /notes/1)"
check '{"ok":false,"error":"write Note.text: expected str, got bool"} [400]' "a Boolean draft is refused before the write" "$(act "$A" "$CSRF" '{"draft":true}' /notes/1)"
check '{"ok":false,"error":"write Note.text: expected str, got null"} [400]' "a null draft is refused before the write" "$(act "$A" "$CSRF" '{"draft":null}' /notes/1)"
check '{"ok":false,"error":"the action'"'"'s arguments must be a JSON object"} [400]' "a body that is not an object answers 400" "$(act "$A" "$CSRF" '[1]' /notes/1)"

# ---- 6. a save commits, and the page and the endpoint show it ----
case "$(act "$A" "$CSRF" '{"draft":"Clay"}' /notes/1)" in
  '{"ok":true,"changed":1,"contract":1,"html":"<!doctype html>'*' [200]') ok "the save commits one change and answers with the page" ;;
  *) bad "the save commits one change and answers with the page" "$(act "$A" "$CSRF" '{"draft":"Clay"}' /notes/1 | cut -c1-120)" ;;
esac
check '{"content":"Clay","bytes":4}' "the JSON endpoint returns the shown values in show order (the document's example)" "$(get -b "$A" "$BASE/api/notes/1")"
has "the page shows the saved text" '<textarea name="draft" data-uruk-t="0">Clay</textarea>' "$(get -b "$A" "$BASE/notes/1")"
check "$COMMITTED" "an empty string is a value: clearing the note saves" "$(committed "$(act "$A" "$CSRF" '{"draft":""}' /notes/1)")"
check '{"content":"","bytes":0}' "the endpoint shows the cleared note" "$(get -b "$A" "$BASE/api/notes/1")"
check "$COMMITTED" "a second save from the same page needs no reload (the action's answer carries the new revision)" "$(committed "$(act "$A" "$CSRF" '{"draft":"First"}' /notes/1)")"

# ---- 7. revisions: a write runs against the revision the author was shown ----
PAGE=$(get -b "$A" "$BASE/notes/1")
CSRF=$(csrf_of "$PAGE")
login "$A2" alice
CSRF2=$(csrf_of "$(get -b "$A2" "$BASE/notes/1")")
check "$COMMITTED" "a second session of the same author loads the page and saves" "$(committed "$(act "$A2" "$CSRF2" '{"draft":"Second"}' /notes/1)")"
like "the first session's stale save is a conflict (409)" '{"ok":false,"error":"revision conflict: Note 1 changed since it was read'*'[[]409]'  "$(act "$A" "$CSRF" '{"draft":"Stale"}' /notes/1)"
check '{"content":"Second","bytes":6}' "a conflict changes nothing" "$(get -b "$A" "$BASE/api/notes/1")"
CSRF=$(csrf_of "$(get -b "$A" "$BASE/notes/1")")
check "$COMMITTED" "after loading the page again the author can save" "$(committed "$(act "$A" "$CSRF" '{"draft":"Third"}' /notes/1)")"
# a session with a token (from another page) that never saw the row
login "$C" alice
CSRFC=$(csrf_of "$(get -b "$C" "$BASE/notes/7")")
like "a write against a row the session never saw is refused (428)" '{"ok":false,"error":"write Note 1: it was not read in the page this action was invoked from'*'[[]428]'  "$(act "$C" "$CSRFC" '{"draft":"Blind"}' /notes/1)"
# a record that does not exist yet
has "a record that does not exist yet opens empty" '<textarea name="draft" data-uruk-t="0"></textarea>' "$(get -b "$A" "$BASE/notes/7")"
check "$COMMITTED" "the first write creates the record" "$(committed "$(act "$A" "$CSRF" '{"draft":"Created"}' /notes/7)")"
check '{"content":"Created","bytes":7}' "the created record reads back" "$(get -b "$A" "$BASE/api/notes/7")"
check 400 "record id 0 is not a record" "$(code -b "$A" "$BASE/notes/0")"
check 400 "a non-numeric record id is not a record" "$(code -b "$A" "$BASE/notes/abc")"
check 400 "a negative record id is not a record" "$(code -b "$A" "$BASE/notes/-1")"

# ---- 8. the owner rule ----
check 403 "another user's page answers 403" "$(code -b "$B" "$BASE/notes/1")"
check '{"ok":false,"error":"Note 1: not yours"} [403]' "another user's endpoint answers 403 with the reason" "$(get -b "$B" -w ' [%{http_code}]' "$BASE/api/notes/1")"
check '{"ok":false,"error":"Note 1: not yours"} [403]' "another user's write answers 403" "$(act "$B" "$CSRFB" '{"draft":"hack"}' /notes/1)"
check "$COMMITTED" "the same user writes a record of their own" "$(committed "$(act "$B" "$CSRFB" '{"draft":"Bob"}' /notes/2)")"
check '{"content":"Bob","bytes":3}' "…and reads it" "$(get -b "$B" "$BASE/api/notes/2")"
check 403 "another account's note event subscription is refused" "$(stream_code -b "$B" "$BASE/_uruk/stream?__path=/notes/1&cursor=0")"
check 200 "the owner's note event subscription is allowed" "$(stream_code -b "$A" "$BASE/_uruk/stream?__path=/notes/1&cursor=0")"

# ---- 9. routing and methods ----
check 404 "no route answers 404" "$(code -b "$A" "$BASE/nope")"
check 405 "a POST to a page answers 405" "$(code -b "$A" -X POST "$BASE/notes/1")"
check 404 "the host's own prefix has no such endpoint" "$(code "$BASE/_uruk/nothing")"
H=$(curl -s -I -b "$A" "$BASE/notes/1" | tr -d '\r')
like "HEAD answers the page's status line" 'HTTP/1.1 200 OK*' "$H"
check "$(get -b "$A" "$BASE/notes/1" | wc -c | tr -d ' ')" "HEAD announces the page's length and sends no body" "$(printf '%s' "$H" | sed -n 's/^Content-Length: //p')"

# ---- 10. sign out ----
check 303 "sign out redirects" "$(code -b "$B" -X POST "$BASE/_uruk/logout")"
check 'null' "a dropped session is gone" "$(get -b "$B" "$BASE/_uruk/me")"

# ---- 11. concurrent requests: the server stays up and the store stays consistent ----
# Two sessions of one author save and load the same note at once, 24 requests
# over 8 connections. Some saves conflict (that is the rule working); the
# stored text must afterwards be one of the drafts, exactly.
D1=$(csrf_of "$(get -b "$A" "$BASE/notes/7")")
D2=$(csrf_of "$(get -c "$A2" -b "$A2" "$BASE/notes/7")")
PIDS=""
k=0
while [ $k -lt 8 ]; do
  curl -s -o /dev/null -b "$A" "$BASE/notes/7" & PIDS="$PIDS $!"
  curl -s -o /dev/null -b "$A" "$BASE/api/notes/7" & PIDS="$PIDS $!"
  curl -s -o "$T/w$k" -b "$A" -H "X-Uruk-CSRF: $D1" -H 'Content-Type: application/json' -d '{"draft":"From one"}' "$BASE/_uruk/action/updateText?__path=/notes/7" & PIDS="$PIDS $!"
  curl -s -o /dev/null -b "$A2" -H "X-Uruk-CSRF: $D2" -H 'Content-Type: application/json' -d '{"draft":"From two"}' "$BASE/_uruk/action/updateText?__path=/notes/7" & PIDS="$PIDS $!"
  k=$((k + 1))
done
# only these: a bare `wait` would also wait for the server
wait $PIDS
check 200 "…the server answers after the burst" "$(code "$BASE/_uruk/me")"
AFTER=$(get -b "$A" "$BASE/api/notes/7")
case "$AFTER" in
  '{"content":"From one","bytes":8}' | '{"content":"From two","bytes":8}') ok "…and the stored note is one of the drafts, exactly ($AFTER)" ;;
  *) bad "…and the stored note is one of the drafts, exactly" "'$AFTER'" ;;
esac

# ---- 12. a long run does not grow the host's memory ----
# 1,125 requests over one connection (a page, an endpoint, a save with its
# re-render): the host's own memory must not grow with the request count.
# The saves come from a page the session loaded first, as a browser's would:
# after the burst its view of the note is otherwise stale, and a stale save
# is a 409. Every save must answer 200: a soak of refused saves proves
# nothing.
if [ "${ASAN:-0}" = 1 ]; then
  echo "  --    the RSS soak is skipped under the sanitizer (its allocator quarantines freed blocks; the leak detector below says more)"
elif [ -r "/proc/$SRV/status" ]; then
  rss() { awk '/VmRSS/{print $2}' "/proc/$SRV/status"; }
  CSRF=$(csrf_of "$(get -b "$A" "$BASE/notes/7")")
  # every word of `args` is free of spaces: it is expanded unquoted below.
  # `--next` starts a transfer with its own options (curl otherwise posts
  # the body to the first URL only, and reverts to GET for the rest).
  seg="-b $A"
  args="-o /dev/null $seg $BASE/notes/1"; k=0
  while [ $k -lt 375 ]; do
    args="$args --next -o /dev/null $seg $BASE/notes/1 --next -o /dev/null $seg $BASE/api/notes/1 --next -o /dev/null $seg -w %{http_code} -H X-Uruk-CSRF:$CSRF -H Content-Type:application/json -d {\"draft\":\"Soak\"} $BASE/_uruk/action/updateText?__path=/notes/7"
    k=$((k + 1))
  done
  R0=$(rss)
  OUT=$(curl -s $args)
  R1=$(rss)
  SAVED=$(printf '%s' "$OUT" | grep -o '200' | wc -l)
  AFTER=$(get -b "$A" "$BASE/api/notes/7")
  if [ "$SAVED" != 375 ]; then
    bad "the soak's 375 saves were committed" "$SAVED answered 200"
  elif [ "$AFTER" != '{"content":"Soak","bytes":4}' ]; then
    bad "the soak's saves reached the store" "'$AFTER'"
  elif [ $((R1 - R0)) -le 1024 ]; then ok "1,125 requests (375 saves) later the host's memory has not grown (${R0} → ${R1} KiB)"
  else bad "the host's memory grows with the request count" "RSS ${R0} → ${R1} KiB over 1,125 requests"; fi
else
  echo "  --    memory soak skipped (no /proc/<pid>/status)"
fi

# ---- 13. the log, and the store after every collection ----
check '{"content":"Third","bytes":5}' "the store is intact after a collection at every request" "$(get -b "$A" "$BASE/api/notes/1")"
stop_server
wait $SRV 2>/dev/null
SRV=
if grep -q 'signal 11\|AddressSanitizer\|Segmentation\|failed in the host' "$T/log"; then
  bad "server log" "$(grep -m1 'signal 11\|AddressSanitizer\|Segmentation\|failed in the host' "$T/log" | cut -c1-160)"
else
  ok "server log clean: no crash, no sanitizer error, no host failure"
fi
if [ "${ASAN:-0}" = 1 ]; then
  if grep -q 'SUMMARY: AddressSanitizer' "$T/log"; then bad "the host exits with nothing leaked" "$(grep -m1 'SUMMARY: AddressSanitizer' "$T/log" | cut -c1-120)"
  else ok "the host exits with nothing leaked (LeakSanitizer, after every request above)"; fi
fi
if [ $fail -eq 0 ]; then echo "host: all pass"; else echo "host: $fail FAIL"; exit 1; fi
