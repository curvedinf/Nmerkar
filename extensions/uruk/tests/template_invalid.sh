#!/bin/sh
# template_invalid.sh — template contract violations are compiler diagnostics.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
reject() {
  name=$1
  want=$2
  file=$3
  if "$NK" --device cpu --emit-c "$file" -o "$T/$name" >"$T/$name.log" 2>&1; then
    bad "$name is rejected" "compiler accepted the invalid template"
  elif grep -F "$want" "$T/$name.log" >/dev/null; then
    ok "$name is rejected with the expected diagnostic"
  else
    bad "$name diagnostic" "missing '$want': $(head -3 "$T/$name.log")"
  fi
}

cat >"$T/broken.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  "<p>{nosuch}</p>"
  ret html
EOF
reject broken "not a shown value" "$T/broken.n"

cat >"$T/unexposed.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  "<form onSubmit={put}><button>go</button></form>" ret html
put: id!
  ret
EOF
reject unexposed "not an action this page exposes" "$T/unexposed.n"

cat >"$T/unquoted.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  put action
  "<button onClick={put('a b')}>go</button>" ret html
put: id!
  ret
EOF
reject unquoted "must be quoted" "$T/unquoted.n"

cat >"$T/postfix.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  "3 n! show"
  "<p>{n 3 gt}</p>"
  ret html
EOF
reject postfix "is not an expression" "$T/postfix.n"

cat >"$T/missing.n" <<'EOF'
use "uruk"
"/x/:id" h page
ret serve
h: id!
  put action
  "<form onSubmit={put}><input name='other'></form>" ret html
put: id! draft!
  ret
EOF
reject missing "no control named 'draft'" "$T/missing.n"

cat >"$T/ambiguous.n" <<'EOF'
use "uruk"
"/x/:id" h page
ret serve
h: id!
  put action
  "<form onSubmit={put}><input name='draft'><input name='draft'></form>" ret html
put: id! draft!
  ret
EOF
reject ambiguous "two controls named 'draft'" "$T/ambiguous.n"

cat >"$T/extra.n" <<'EOF'
use "uruk"
"/x/:id" h page
ret serve
h: id!
  put action
  "<form onSubmit={put}><input name='draft'><input name='zzz'></form>" ret html
put: id! draft!
  ret
EOF
reject extra "field 'zzz' is not an argument" "$T/extra.n"

cat >"$T/arity.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  put action
  "<button onClick={put(1)}>go</button>" ret html
put: id! draft!
  ret
EOF
reject arity "takes 2 browser argument(s), got 1" "$T/arity.n"

cat >"$T/unknown.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  1 a! show
  "<p>{frobnicate(a)}</p>" ret html
EOF
reject unknown "unknown function 'frobnicate'" "$T/unknown.n"

cat >"$T/op_arity.n" <<'EOF'
use "uruk"
"/x" h page
ret serve
h:
  1 a! show
  "<p>{format_int()}</p>" ret html
EOF
reject op_arity "format_int takes 1 argument(s), got 0" "$T/op_arity.n"

cat >"$T/bad_type.n" <<'EOF'
use "uruk"
"Note" { "owner" "int" "text" "str" } model
"/x/:id" h page
ret serve
h: id!
  put action
  "<form onSubmit={put}><input type='checkbox' name='draft'></form>" ret html
put: id! draft!
  ret id "Note.text" draft write
EOF
reject bad_type "type 'bool', expected 'str'" "$T/bad_type.n"

cat >"$T/bad_literal_type.n" <<'EOF'
use "uruk"
"Note" { "owner" "int" "text" "str" } model
"/x/:id" h page
ret serve
h: id!
  put action
  "<button onClick={put(true)}>go</button>" ret html
put: id! draft!
  ret id "Note.text" draft write
EOF
reject bad_literal_type "type 'bool', expected 'str'" "$T/bad_literal_type.n"

if [ $fail -eq 0 ]; then echo "template_invalid: all pass"; else echo "template_invalid: $fail FAIL"; exit 1; fi
