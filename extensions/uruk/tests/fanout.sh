#!/bin/sh
# fanout.sh — independent item leases, coordinator recovery, and empty fanout.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
PORT=${PORT:-8902}
BASE=http://127.0.0.1:$PORT
T=$(mktemp -d)
DB=$T/ledger.db
SRV=
PROG=
start_server() {
  URUK_DB=$DB URUK_PORT=$PORT URUK_POOLS=default:2 "$PROG" >>"$T/log" 2>&1 &
  SRV=$!
  i=0
  while [ $i -lt 100 ]; do
    curl -s -o /dev/null --max-time 1 "$BASE/_uruk/me" && return 0
    i=$((i + 1)); sleep 0.1
  done
  return 1
}
stop_server() {
  [ -n "$SRV" ] || return 0
  kill -TERM "$SRV" 2>/dev/null
  wait "$SRV" 2>/dev/null
  SRV=
}
kill_server() {
  [ -n "$SRV" ] || return 0
  pkill -KILL -P "$SRV" 2>/dev/null
  kill -KILL "$SRV" 2>/dev/null
  wait "$SRV" 2>/dev/null
  SRV=
}
trap 'stop_server; if [ "${KEEP:-0}" = 1 ]; then echo "kept: $T"; else rm -rf "$T"; fi' EXIT
fail=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n      %s\n' "$1" "$2"; fail=$((fail + 1)); }
has() { case "$3" in *"$2"*) ok "$1" ;; *) bad "$1" "missing '$2' in: $3" ;; esac; }
check() { if [ "$3" = "$1" ]; then ok "$2"; else bad "$2" "got '$3', want '$1'"; fi; }
login() { curl -s -c "$1" -d user=alice "$BASE/_uruk/login" >/dev/null; }

if command -v fuser >/dev/null 2>&1; then fuser -k "$PORT/tcp" >/dev/null 2>&1; sleep 0.2; fi
"$NK" --device cpu -c "$REPO/extensions/uruk/tests/apps/fanout/main.n" -o "$T/app" >"$T/build.log" 2>&1 || {
  echo "cannot build"; cat "$T/build.log"; exit 2;
}
PROG=$T/app
start_server || { echo "server did not start"; cat "$T/log"; exit 2; }
login "$T/alice"
EMPTY=$(curl -s --max-time 10 -b "$T/alice" "$BASE/api/empty")
has "an empty fanout collects an empty list" '"r":[]' "$EMPTY"

curl -s --max-time 20 -b "$T/alice" "$BASE/api/batch" >"$T/batch-response" 2>/dev/null &
CLIENT=$!
sleep 0.4
BID=$(sqlite3 "$DB" 'select id from jobs where label="weave:reports" order by id desc limit 1;')
[ -n "$BID" ] && ok "the fanout job is durable before the kill" || bad "the fanout job is durable before the kill" "no job row"
kill_server
wait "$CLIENT" 2>/dev/null
start_server || { echo "server did not restart"; cat "$T/log"; exit 2; }
login "$T/alice2"
i=0
while [ $i -lt 150 ]; do
  STATE=$(sqlite3 "$DB" "select state from jobs where id=$BID;")
  [ "$STATE" = done ] && break
  sleep 0.1; i=$((i + 1))
done
check done "the killed fanout finishes after restart" "$STATE"
RESULT=$(sqlite3 "$DB" "select result from jobs where id=$BID;")
check '[4,6,8,2]' "the recovered coordinator publishes results in completion order" "$RESULT"
CHILDREN=$(sqlite3 "$DB" "select count(*) from steps where fanout_parent<>0;")
check 4 "the fanout has four independent item rows" "$CHILDREN"
LEFT=$(sqlite3 "$DB" "select count(*) from steps where fanout_parent<>0 and state<>'done';")
check 0 "every recovered item row is done" "$LEFT"
PARENT=$(sqlite3 "$DB" "select state||':'||item_index from steps where id=(select fanout_parent from steps where fanout_parent<>0 limit 1);")
check 'done:-2' "the coordinator landed once after expansion" "$PARENT"
EVENTS=$(sqlite3 "$DB" "select detail from events where kind='claimed' and detail like '%\"item\"%' limit 1;")
has "item claims carry a stable item index" '"item":' "$EVENTS"
stop_server
if [ $fail -eq 0 ]; then echo "fanout: all pass"; else echo "fanout: $fail FAIL"; exit 1; fi
