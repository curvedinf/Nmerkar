#!/bin/sh
# acceptance.sh — the Implementation and acceptance table from
# Nmerkar-Uruk.md, run against disposable databases and ledgers.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/../.." && pwd)
NK=${1:-$REPO/comp/target/release/nk}
T=$(mktemp -d "${TMPDIR:-/tmp/opencode}/uruk-acceptance.XXXXXX")
trap 'rm -rf "$T"' EXIT
export TMPDIR=${TMPDIR:-/tmp/opencode}
fail=0
run_gate() {
  name=$1; shift
  log=$T/$name.log
  printf '  ..    %s\n' "$name"
  if ! "$@" >"$log" 2>&1; then
    printf '  FAIL  %s\n' "$name"
    cat "$log"
    exit 1
  fi
  skip=0
  if [ "$name" = browser ] && ! grep -q '^browser: all pass$' "$log"; then skip=1; fi
  if [ "$name" = identity ] && ! grep -q '^identity: all pass$' "$log"; then skip=1; fi
  if [ $skip -eq 1 ]; then
    printf '  FAIL  %s was skipped; acceptance is unverified\n' "$name"
    cat "$log"
    exit 1
  fi
  tail -1 "$log"
}

# Rows 1–2: strict operations and strict saved-Weave edges on both targets.
run_gate strict_boundaries sh "$HERE/tests/strict_boundaries.sh" "$NK"
# Rows 3, 9–14, 20: forms, actions, drafts, patches, and literal markup.
run_gate host sh "$HERE/tests/host.sh" "$NK"
run_gate template sh "$HERE/tests/template.sh" "$NK"
run_gate template_invalid sh "$HERE/tests/template_invalid.sh" "$NK"
run_gate browser sh "$HERE/tests/browser.sh" "$NK"
# Rows 4–5: worker contracts, bounds, zero, and exact int64 transport.
run_gate worker_contract sh "$HERE/tests/worker_contract.sh" "$NK"
# Dynamic fn cells fail closed when neither arguments nor results have a schema.
run_gate dynamic sh "$HERE/tests/dynamic.sh" "$NK"
# Rows 15–18: durable graphs, recovery, retries, schedules, and fanout.
# Row 15 is the held-grammar flow: spelling 2, editable note, release grammar
# with 1, publish 3.
run_gate jobs sh "$HERE/tests/jobs.sh" "$NK"
run_gate weave sh "$HERE/tests/weave.sh" "$NK"
run_gate held_grammar sh "$HERE/tests/held_grammar.sh" "$NK"
run_gate fanout sh "$HERE/tests/fanout.sh" "$NK"
run_gate durable sh "$HERE/tests/durable.sh" "$NK"
run_gate durable_multi sh "$HERE/tests/durable_multi.sh" "$NK"
# Rows 6–8 and the typed-channel/isolation cases. Row 7 includes revocation
# during a running job: the open stream must stop publishing the result.
run_gate revocation sh "$HERE/tests/revocation.sh" "$NK"
# Adverse ticket coverage: a forged {__uruk_job:id} map must not read another
# principal's job through status, events, result, or show.
run_gate ticketauth sh "$HERE/tests/ticketauth.sh" "$NK"
run_gate sandbox sh "$HERE/tests/sandbox.sh" "$NK"
run_gate supervisor sh "$HERE/tests/supervisor.sh" "$NK"
run_gate supervisor_create sh "$HERE/tests/supervisor_create.sh" "$NK"
run_gate ur_api sh "$HERE/tests/ur_api.sh" "$NK"
run_gate background sh "$HERE/tests/background.sh" "$NK"
run_gate memory sh "$HERE/tests/memory.sh" "$NK"
run_gate identity sh "$HERE/tests/identity.sh" "$NK"
run_gate channel sh "$HERE/tests/channel.sh" "$NK"
run_gate grants sh "$HERE/tests/grants.sh" "$NK"
# The remaining operation and compiler surfaces.
run_gate apply sh "$HERE/tests/apply.sh" "$NK"
run_gate labels sh "$HERE/tests/labels.sh" "$NK"
run_gate contract sh "$HERE/tests/contract.sh" "$NK"
run_gate urukplan sh "$REPO/comp/tests/urukplan.sh" "$NK"
# The CLI gate calls `nk uruk test` itself; force its nested invocation to
# smoke-only so the acceptance runner cannot recurse into itself.
run_gate urukcli env NK_URUK_TEST_SMOKE=1 sh "$REPO/comp/tests/urukcli.sh" "$NK"
# Final-review regressions: action contracts, pending/error rendering,
# long-value idempotency, trusted tickets, fanout bounds, multi-TU builds,
# route-scoped explain, and client literal filtering.
run_gate review sh "$HERE/tests/review.sh" "$NK"

printf '  ok    acceptance table complete (20 proposal rows plus dynamic-contract and final-review adverse coverage)\n'
printf 'acceptance: all pass\n'
