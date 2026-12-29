# Refactor follow-ups (remaining work)

The 2026-12-19/20 refactor and the five project improvements are complete
in the working tree and **uncommitted**, awaiting review. What they changed
is in `SPEC_HISTORY.md` "v16.2.1" (including the defects found along the
way); how to verify the compiler is the Testing section of `AGENTS.md`.
Checkpoints in the ignored, disposable `agents/tmp/`:
`refactor-backup-final-3pieces/` is the final state (sources, gates, docs),
`refactor-baseline-2026-12-19/` the pre-refactor compiler. This record holds
only what is still open.

## Open

- **CI has never run on GitHub.** The `unit-and-gates` and `parity` jobs in
  `.github/workflows/unix-qc.yml` were validated by running each command
  locally, not by a real Actions run; the workflows also now build the
  transpiler (`workspaces: | comp / trans`), which they did not before.
  Expect first-run friction (runner tool versions, `cross`, wasm target).
- **GNU tool gate is red at `HEAD` for `wc`** (stdin column widths;
  6/7): the user's uncommitted transpiler work in `trans/tests/gnu/` and
  `examples/gnu/{tr,wc}.n` is in flight — not a compiler regression.
  `trans/tests/gnu/run.sh` rewrites `examples/gnu/*.n`; run it only in a
  `HEAD` export (`git archive HEAD | tar -x -C <dir>`), never in the tree.
- **Strictness gap: a strict value used as a `while` cond is not
  rejected.** SPEC "Strictness" lists the truthiness contexts that reject
  a strict operand: "an `if`/`if_else` condition, and the value returned by
  a `while` cond label or a `filter`/`any`/`all` predicate". Since v16.1 a
  `while` cond may also be a plain value, and that form is unchecked:
  `1 strict c while` compiles with no diagnostic, while
  `1 strict yes no if_else`, a cond label returning a strict value, and
  `not` are all rejected. The strictness pass's `while` arm
  (`comp/src/front/strict.rs`) only checks a cond label's return. Closing
  it rejects programs that compile today, so it is a decision, not a fix:
  reject like `if`, then amend the SPEC sentence to "an
  `if`/`if_else`/`while` condition".
- **The runtime parameter guard has no end-to-end gate.** The die text
  (`label 'x': missing parameter 'y' …`) is baked into every emitted
  program, so the emitted-output oracle pins its text, but no gate makes
  the guard fire: every route tried (short direct and dynamic calls,
  `for`/`if`/`spawn` callbacks) is rejected earlier by the static arity
  check. A file whose only label declares a parameter reaches it
  (`nk lib1.n` → the guard dies at L2); that is a reachable case if a
  regression test is wanted.
- **GPU-path codegen has no output oracle.** `emit_snapshot.sh` and the
  QC run the compiler with `--device cpu`; the default (Vulkan) device is
  exercised only when the parity suite's native oracle happens to compile a
  program, and nothing compares what it emits. A duplicate
  `uf_spv_task_…` definition surfaced only once `t09` reused a task name,
  and a silently lost task fusion (stale weave entry) not at all. A
  default-device pass of the emit oracle needs the Vulkan toolchain on the
  machine, so decide whether it is a required or an optional gate.
- **Invalid-type diagnostics differ per target** (`die-any` in
  `comp/tests/conformance.tsv`; the C runtime's generic `handle is null`
  vs the JS runtime's per-op messages). Aligning them means touching most
  ops on both runtimes.
- **Odd-program divergence, pre-existing**: a side effect inside a `ret`
  operand that runs in an inlined `for` body (`ret print`) prints a stale
  shared value natively and the final one on JS. Not reachable by sane
  programs; no fix attempted.
- Not attempted from improvement 5: the store-between-call-arguments
  splice (`100 3 x! 5 'add2`); needs static detection and no cheap safe
  rule was found.
- The one-off migration scripts (op-registry generator, `emit_range`
  splitter, runtime extractor) were session-local and are gone; nothing in
  the repo needs them.

## Process lesson (promoted to AGENTS.md "Development Notes")

- A script with a wrong edit region deleted code in the uncommitted tree and
  there was no backup; the file had to be rebuilt by replaying every recorded
  step. Checkpoint before scripted changes; derive code regions by bracket
  matching, never by line-prefix search.
