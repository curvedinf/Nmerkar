# SPEC_HISTORY.md — Operation History

When each operation (opcode) was added or changed, newest first, one
sentence per operation. Dates and commit hashes are from `git log`; slot
numbers are the current `OP_NAMES` indices in `comp/src/lex.rs`. Retired
operations are listed with their fate. Behavior-only changes (same opcode,
new semantics or performance) are listed under the commit that made them.

## 2026-12-30 — Uruk background stage queues

- **Trusted background workers and deferred continuation**: `urbackground`
  submits durable labels or saved weaves without waiting, while
  `URUK_TRUSTED_POOLS` explicitly permits selected pools to use the existing
  model request/commit path in the parent host. Other workers remain
  read-only. `urdefer` unwinds a trusted attempt into a delayed, lease-checked
  ledger continuation without consuming the retry budget; jobs and steps gain
  migrated `available_at` readiness columns.
- **Pipeline integration**: `oish-server` submits a saved `dealFlow` graph and
  individual stage workers to the `pipeline` pool. Per-stage pause, concurrency,
  rate, and backlog guards defer work, and retry submits a fresh dependent
  inspection without blocking the management request.

## 2026-12-30 — Uruk prefixed model API and batch access

- **Uruk `ur...` operations**: prefixed names cover model registration, routes,
  field access, writes, templates, and jobs while the original spellings remain
  deprecated compatibility aliases. `urfield`/`urinvoke` separate model reads
  from worker calls; `urfields`/`urwrites` add ordered descriptor-based batch
  access with request-local identity dictionaries.
- **Uruk unit-of-work and links**: staged writes are visible to later reads in
  the same action, bulk writes retain per-row revision/coalescing and atomic
  commit behavior, and `ref:Model` fields plus `urlink` add validated many-to-one
  references without implicit graph traversal. Literal bulk descriptors feed
  supervised write grants; computed descriptors remain runtime-checked.

## 2026-12-29 — Uruk isolation, action grants, and acceptance

- **Uruk invocation pool and typed channel**: supervised requests and worker
  claims use bounded prestarted children with epoch invalidation,
  dispatch-time shared-variable snapshots, parent-validated entry/request
  identity and operation masks, and parent-mediated synchronous `on … apply`.
  Memory-budget rollback and fail-closed untrusted identity checks are gated;
  a successful privileged UID transition remains environment-dependent.
- **Uruk per-action job grants**: the build plan derives direct-label and
  saved-Weave task grants from each action label body and emits them into the
  action contract. The parent rejects an ungranted staged job before commit;
  `grants.sh` covers both a normal action and a compile-time forged job.
- **Uruk acceptance and browser boundaries**: `nk uruk test` runs the complete
  proposal acceptance table, including strict boundaries, durable recovery,
  memory limits, path-scoped event authorization, stale-generation handling,
  and the CLI gate without recursive acceptance runs.

## 2026-12-28 — Uruk durable jobs, build plan, and exact transport

- **Uruk jobs**: the extension now declares `on`, `job`, `input`, `every`,
  `status`, `result`, `events`, `cancel`, and `worker`, backed by a SQLite
  ledger with per-task Weave dependencies, fanout collection, worker leases,
  retries, schedules, cancellation, name recovery, and SSE replay. Tickets
  support both postfix operations and receiver-method syntax through the
  runtime's extension-send fallback. Fanout uses independently leased item
  steps and a durable coordinator.
- **Uruk build plan**: the compiler records Uruk route/model/action/template
  information and emits `uf_uruk_ltab` for application-label calls from
  templates. The native label lookup now consumes that table.
- **Exact browser integers**: Uruk JSON uses `{"$i64":"decimal"}` outside
  JavaScript's safe range, with recursive native decoding and browser
  `BigInt` revival/re-encoding. Core JSON behavior is unchanged.
- **Browser runtime**: form validation, whole-form pending suppression,
  ready-state tracking, keyed patch/listener reconciliation, and SSE
  consumption with cursor reconnect and terminal refresh-and-patch are
  implemented, with host/template/jobs/weave/browser regression gates.
- **Durable model storage and contracts**: `URUK_DB` now persists model rows
  alongside jobs and reloads them at startup. Action commits cover model
  changes and staged jobs in one SQLite transaction with rollback backups.
  Contract version 1 and emitted action parameter types add runtime tag and
  version validation while preserving legacy request behavior.
- **Uruk boundary contracts**: the compiler now derives label parameter and
  result schemas, including required types across saved-Weave edges and
  bounded registered-worker counts. Action requests bind fields by name and
  validate known types even without a contract version. Multi-field durable
  rows commit every field, and staged jobs share the action transaction even
  when model rows are process-memory only.
- **Uruk invocation supervisor**: `URUK_SUPERVISOR=1` (also enabled by `nk
  uruk dev/test`) runs requests and worker claims in single-invocation
  children with clean environments, bounded shared-memory commits, read-only
  ledger access, seccomp, resource limits, and parent-death signalling.
  Deadline rollback and post-failure responsiveness are gated by
  `supervisor.sh`; scheduled jobs yield to ordinary work in the claim order.
- **Uruk per-item fanout**: saved-Weave fanout now expands once into durable
  child steps with independent leases and stable item indices. A coordinator
  collects their ordered results, releases dependents, and recovers after a
  host kill; empty inputs complete with `[]`. `fanout.sh` covers recovery and
  item metadata in both host modes.
- **Uruk typed browser and form boundaries**: hydration carries action
  parameter schemas, numeric controls are decoded only in their control
  context, URL-encoded form values receive the same host-side schema checks,
  and ticket results are checked against their producing schemas. Numeric
  strings in arbitrary JSON payloads remain invalid.
- **Uruk boundary strictness**: registered route/action/worker parameters,
  worker and saved-Weave results, host-produced values, and named `show`
  bindings start strict by default. Coercing operations require explicit
  `loose` handling; native and JavaScript strict diagnostics and Weave edge
  provenance are covered by `strict_boundaries.sh`.
- **Uruk CLI and client modules**: `nk uruk dev/build/explain/test` are
  implemented, with cached native builds, disposable-ledger smoke tests, and
  callable `.client.js` exports for reachable pure helpers.
- **Uruk template contracts**: statically visible template-content violations,
  including unknown actions/values, malformed expressions, form-control
  mismatches, and argument-count errors, are now compile-time diagnostics.
  Invalid fixtures moved to `template_invalid.sh`; valid rendering and
  runtime-failure coverage remains in `template.sh`.
- **Strict Weave contracts**: saved and scheduled Weave DAG metadata is
  preserved through merging, and strict producer returns taint receiving
  task inputs (including fanout elements). Coercing uses are rejected with
  producer/consumer task names; explicit `loose` remains the escape hatch.
- **Weave object layout and GC**: the built-in `Weave.tasks` field now uses
  the full-`Cell` offset 0 required by `parse_struct`, and the GC object
  marker strides by `sizeof(Cell)` rather than 8 bytes. This fixes saved
  Weave field access and out-of-bounds marking; the C/JS emit snapshots were
  intentionally regenerated for the runtime change, while IR snapshots stayed
  unchanged.

## 2026-12-20 — v16.3: extensions

Ops declared outside the compiler (SPEC "Extensions"). An extension is one
file, `<name>.nkext`: it declares each op — stack effect, capability,
coercion, JS support, usage — and carries the implementations as C and JS
fragments that the compiler inlines after and into the runtimes. `use
"name"` loads it on a search path of its own (`extensions/` walking up from
the input, `./extensions`, `~/.nk/extensions`, `$NKEXTPATH`), next to the
`.ufm` binding manifests.

- **Spelling**: a `use`d extension's ops are words of that file. Bare
  names are first-come-first-served among the file's extensions, in `use`
  order; every op is also `ext.name`, which always reaches its declarer. A
  core word cannot be declared; a variable, parameter, destructuring bind
  or label cannot take an extension op's word. Both encodings write the
  ASCII word — the dense lexer used to reject a `.` after an ASCII word.
- **Gates**: an op's `cap` is checked at compile time like a core op's, and
  the compiler emits the runtime-ceiling check at each call site (a
  fragment is not part of the runtime and cannot be relied on to gate
  itself).
- **One registry**: `ops::by_helper` serves extension rows from a
  per-process overlay, so the arity and strictness passes and both backends
  need no extension-specific paths; the emitters inline the fragments, so
  emitted C and JS stay self-contained and the cache keys on the manifest.
- `nk ext` / `nk ext <name>`.
- The wasm compiler build loads no extensions (it has no disk).
- **Running Nmerkar code from a fragment** (SPEC "Extensions"): the
  runtime's re-entrant call (`uf_call_fn`), its contained form
  (`uf_try_once`) and the spawn thread pattern are now the documented
  fragment API, with the `callback=`/`callback-op` manifest flags, which the
  arity and strictness passes read from the registry like a core op's. A
  contained `die` keeps its message per thread (`uf_die_last()`); the
  runtime gained that one buffer, so every emitted C changed.
- Gates: `comp/tests/exts/{fixture,fixture2}` through eleven conformance
  rows (native = JS, both `use` orders, the namespaced path, a callback on
  both targets); the QC checks both capability gates, the contained call,
  the cross-thread call and the declared-callback arity check; `ext.rs`
  unit tests (manifest, search path, first-come names, the JS runtime
  anchors).
- **Label placement with anonymous functions** (SPEC "Names, labels, and
  variables"): the hoist scan bailed out when an anonymous function
  followed a label body in the main flow and left the token queue
  untouched — so a labels-first file began executing inside its first
  label, whose `ret` absorbed the main flow's first tokens: the program
  silently did nothing (or crashed). The scan now steps over an anonymous
  function as one unit of main code. `t32_selfmethod.n` had the shape and
  passed only through its `entry` marker. Gate: a `parse.rs` unit test.
- **Uruk, the host core** (SPEC "Uruk"): the first extension,
  `extensions/uruk` — eleven ops (`model page api public me action show
  read write html serve`), an HTTP/1.1 host, sessions, a model store with
  revisions and the owner rule, server-rendered templates, POST actions
  and the browser runtime. No core opcode changed. Gates:
  `extensions/uruk/tests/host.sh`, `tests/template.sh` (each also under
  the address sanitizer with the leak detector on and a collection at
  nearly every request) and `tests/browser.sh`, which drives the editor in
  a headless Chrome through the DevTools protocol with no packages.
- **Cache key** (SPEC "Extensions"): the compiled-program cache keys on the
  fragments and assets a manifest loads from files, not only on the
  manifest's own text — an edited fragment used to reuse the stale binary.
- **Running host code contained** (SPEC "Extensions"):
  `uf_try_host(ctx, fn, arg)` runs a fragment's own function contained, so
  a host's runtime work between handlers — parsing a request body — cannot
  end the process. A contained call now also unwinds the protect stack an
  op left open when it died between `UF_PROTECT` and its `UF_UNPROTECT`
  (`uf_tr_depth()`); before, the next collection read a frame that was
  gone. The runtime changed, so all 105 emitted-C digests were
  re-recorded: each new output equals its recorded digest once the
  containment block is put back (JS and IR digests unchanged). Gate: the
  fixture's `hostdie`, both paths, in the QC.
- `comp/tests/pkg_gate.sh`: the compiler path is made absolute — the tool
  phase runs from a throwaway directory, where CI's relative path did not
  resolve.

## 2026-12-20 — v16.2.1: conformance fixes (no opcode changes)

Found by the new per-op conformance gate (`comp/tests/conformance.tsv`);
each is a behavior fix on both targets unless noted.

- **Label-placement independence** (SPEC "Names, labels, and variables"):
  the hoist scan now ends a label body at a depth-0 `if_else`, `break`, or
  `continue` that is followed by another label. A labels-first program whose
  first body ended in `if_else` (allowed: such bodies need no `ret`) made
  the scan run into the next label and give up, so the program kept the old
  layout and execution began inside that first label
  (`label '…': missing parameter`). Mid-body transfers (`… break if`,
  statements after an `if_else`) are unaffected.
- **`if` / `if_else` on the JavaScript target**: outside tail position the
  branch's return value is now discarded, as the C target does and the
  stack effect says (`cond body →`). It used to stay on the stack, so
  `3 4 lt yes no if_else print` printed the branch's value under JS and
  died with a stack underflow natively.
- **`top_n`** (slot 208): a non-dict argument dies `TOPN: not a dict` on
  the native target (it segfaulted); the message matches the JS target.
- **`split`** (slot 94): no longer destructive. It used to NUL-terminate each
  field in the caller's string (the pieces are zero-copy views), so the
  source read back truncated; the JavaScript target never did, and a view
  into `mmap`'d file data was not writable. The pieces are still zero-copy
  views, into a private copy of the bytes; the cost is one copy per split.
- **`eq` on strings** (slot 90): no code change — it has compared by content
  since the content-coercion work, but the agent skill template still
  called it unreliable; the template and SPEC "Equality" now say strings
  compare by content.
- **Array/tensor allocator** (`uf_gc_arr_block_t`): the block pointer was
  read uninitialized whenever the `mmap` path did not apply — every
  allocation under 2 MiB. A stale non-null stack slot skipped `malloc` and
  the header was written into whatever that pointer used to name. Generated
  programs compile with `-w`, which hid the compiler's warning; the runtime
  is now built as a real translation unit under `-Wall -Wextra -Werror` by
  `comp/tests/runtime_check.sh`, which also runs `comp/runtime/c/selftest.c`
  (39 unit checks on the runtime's own helpers). `die` is `_Noreturn`, and
  the unreferenced `uf_local_counts` static is gone.
- **String hash** (no change): `uf_fnv`, `parse::fnv64`, and the JS runtime
  use FNV-1a's step with offset basis `1469598103934665603`, not the
  standard `14695981039346656037`. Kept — it decides dict slot order and the
  method-table hashes — and now stated in the code and pinned by the
  self-test instead of being described as standard FNV-1a.
- **Numeric context, `fn` operand**: a fn cell now coerces to `NaN` on both
  targets (new row in SPEC "Numeric context"). The native runtime returned
  the code address and the JS runtime `0`, so a missing call quote
  (`1 sq add`) printed a plausible-looking number natively.

Found while consolidating the compiler's per-label tables (not by the
conformance gate):

- **Frame sizes** (SPEC "Names, labels, and variables", "Tail-position if"):
  the scope pass folds a shared read-modify-write (`cnt++`, `x n add x!`)
  into one atomic op and drops the `Nop`s that leaves, which shifts every
  later label. Frame sizes stayed keyed by the pre-shift pcs, so a call body
  after the first dropped `Nop` looked its frame up under a pc that was no
  longer a label and got 0. Its calls then placed the callee's frame past 0
  caller slots, so the callee's local aliased the caller's (a helper printed
  the callee's `7` instead of its own `6`), and a spawned body was given a
  zero-sized frame for the slots it owns. A body's id is its entry label's
  pc and now shifts with the label, on both targets. `t17_strict` and three
  benchmarks compiled with a wrong frame table; their output did not depend
  on it. Gate: `comp/tests/t39_framekey.n`.
- **Weave task inputs** (SPEC "Static DAG"): a node input may name a node
  task anywhere in its block, but the input indices were resolved while
  later tasks were still unnumbered, so a task inputting one defined later
  stored the unset sentinel — and the cycle check indexed with it. Every
  cycle (each contains such a reference) crashed the compiler with an
  internal panic instead of the reported `WEAVE: cycle in task DAG`, and a
  valid DAG written dependency-last crashed too. The indices are now
  numbered for the whole block before any input is resolved. Gate: case 3
  of `comp/tests/t09_weave.n`; `web/tests/neg_cycle.n` is rejected with the
  diagnostic (exit 1, not 101).
- **Parameter-guard die text**: a label can carry several names (`pub`
  labels also answer to their bare name; alias twins share a pc), and the
  missing-parameter message baked into the emitted code took whichever name
  a hash-map yielded first — `--emit-c` of one such program differed
  between runs of the same compiler. It now names the first in
  `(pc, name)` order, as every emitted label table does. Gate: case 8 of
  `comp/tests/t27_callable.n`, which puts a two-name label in the
  determinism oracle's corpus.
- **Pcs stored in the program** (weave task entries, init entry points):
  the Nop drop that mis-keyed frame sizes (above) shifted two more
  pc-valued records that nothing re-based — a weave task's entry, fixed
  when the weave is lowered, and the init units' entry points. A weave
  after the fold entered its tasks at the wrong instruction: the
  JavaScript target started each task segment mid-body and the program
  died (exit 1, no output), while natively only the GPU fusion was lost.
  An init thread after one skipped its first instructions, with exit 0.
  Both now shift with the instructions. Gates: the weave case in
  `comp/tests/t39_framekey.n`, which the parity suite runs on both
  targets; `examples/dirtest` opens with the fold.
- **Shared-variable declaration site** (SPEC "Shared variables"): the SPEC
  says each TU's own top-level prefix declares shared vars — "an `init` TU
  publishes cross-thread state this way" — but since v16 only the first
  unit's prefix was scanned (the per-unit scan fed the dynamic-call
  rewrite's name list instead). An init unit's top-level assignment stayed
  a body-local, and the thread publishing it failed with a name collision:
  the README's directory-mode example (`examples/dirtest`) did not
  compile. Each unit's prefix declares shared vars again. Gate:
  `qc/unix.py` runs `examples/dirtest` and checks its output.
- **GPU task kernels**: a fused weave task's kernel was named from the task
  *name*, so two weaves reusing a name (`a` in each — legal, tasks are
  told apart by their entry) defined one `uf_spv_task_…` array twice, and
  the generated C did not compile under the default device (exit 1;
  `--device cpu` was fine). Kernels are named per task entry now. Exposed
  by case 3 of `comp/tests/t09_weave.n`, which the parity suite's native
  oracle compiles on the default device.

Also in this revision (tooling, no semantics): deterministic emitted C/JS,
`nk --dump-ir`, the emitted-output and IR snapshot oracles, the op registry,
the per-op conformance gate, the runtime source-file check, and a front end
whose passes return their diagnostics — each is a
`run(&mut Program, &Ctx) -> Result<(), Diagnostic>` in one table that
`front::compile_traced` walks, so tests match on the `Diagnostic` and the
wasm build returns a pass's error instead of aborting (lex and parse errors
still panic there).

## 2026-10-18 — v16.2: walk, shell argv form, label-placement independence, -e/--allow, GC fixes

- **`walk`** (slot 1, revived from `dup`; glyph 🐾):
  `root pattern → list`, recursive file listing. Regular files whose
  basename matches the fnmatch pattern, full paths sorted lexicographically,
  directories traversed but not returned, symlinked directories not
  followed, unreadable subdirectories skipped (only an unopenable root
  dies). Capability `fs.read` + workspace gate at the root — directory
  work no longer needs `proc`/`find`/`xargs`. JS target walks the in-memory
  fs table with the same filtering/sorting. Gate: `comp/tests/t36_walk.n`
  (fixture tree `comp/tests/walktree/`).
- **`shell` argv list form**: a list-of-strings operand execs argv directly
  (`execvp` + the same pipe/tmpfile capture), no `/bin/sh` and no quoting —
  identical `[stdout, stderr, status]` result and `proc` gate as the string
  form. Elements must be strings; empty list dies. Win32 keeps the string
  form only. Gate: `comp/tests/t38_shell.n`.
- **Label-placement independence**: the parser hoists top-level label
  bodies behind the main flow (token-level pre-pass; canonical main-first
  programs are untouched, byte-identical). Before, a label defined before
  or between main statements became `pc 0` (arity death at startup) and its
  greedy `ret` absorbed the following main code as its return operand.
  A body ends at its first `ret` at anon-depth 0 plus that `ret`'s
  same-line operand tokens. Gate: `comp/tests/t37_entryorder.n`.
- **GC-root fixes (signal-11 class)**: `op_sh` created its result cells
  before the protecting `UF_PROTECT`, so a collection during a
  large-output string allocation swept them (≥1 MB shell output segfaulted;
  cells are now created and pushed into a pre-protected, pre-sized Dyn).
  The two `for`-loop emitters held the iterated collection in a bare C
  local across the body — a GC inside an allocating callback
  (`file_fold_lines` over a big file) swept it ("index out of bounds");
  both sites now `UF_PROTECT` the collection, with the unprotect placed on
  the loop-exit label so `break` cannot skip it. Regression gates in
  `comp/tests/t38_shell.n`.
- **CLI**: `-e/--eval SRC` — explicit inline source as the main TU (no
  file-existence probing; positional inputs behind it must be files);
  `--allow CAP[,CAP…]` — a human grant restoring a policy-denied capability
  for one invocation, applied after the policy and before `--sandbox`
  tightening (which still wins), reported by `--caps`.
- **Sandbox**: workspace roots of `~` / `~/…` now expand to `$HOME`
  (previously resolved as a literal `~` directory under the program,
  blocking every fs path under policies using it, e.g. `build`).
- Denial messages and the runtime label-arity guard now state the remedy
  (`--allow <cap>`) and the expected operand count.
- **Dense glyphs for the last text-only ops** (2026-10-19, same changeset):
  `walk` 🐾 U+1F43E (slot 1), `consume` 🍴 U+1F374 (83), `cap` 🔑
  U+1F511 (86), `caps` 📋 U+1F4CB (87) — all verified single-token in the
  Qwen3-0.6B tokenizer and collision-free against the opcode/v/l spaces.
  Every live op is now writable in dense source; 199/199 glyphed.

## 2026-10-16 — documentation: no stack-speak ("push"/"pop") in language docs

- All language-facing documentation (SPEC prose, README, AGENTS, the
  `nk -s` agent skill template, `nk --help`, and the opcode usage strings)
  now describes evaluation in value/result terms — "evaluates to",
  "returns", "the body receives", "consumes" — instead of Forth-style
  "pushes"/"pops". The managed hidden stack stays an implementation
  detail on purpose: readers (and LLMs) should model the language as a
  traditional one — named variables, literals, and operation results.
  Stack-effect signature columns (`a b → c`) are unchanged, the `pop`/`append`
  opcode names are unchanged, and quoted runtime error strings (e.g.
  `stack underflow in op_print`) are unchanged. No compiler behavior
  change.

## 2026-10-16 — helper methods (partition/pairs/dict/compact/merge) + arity-2 builtin-send fixes

- Five **dispatch-only helper methods** (no bare ops, no opcode slots;
  implementations in both preludes, selectors registered in the send
  fallbacks): `partition` (list/arr/tensor, n balanced groups — Wove's
  `batch`), `pairs` (dict → `[[k v] …]` — Wove's `undict`), `dict`
  (pairs → dict — Wove's `redict`), `compact` (list minus nulls, other
  falsy kept — Wove's `denone`), `merge` (dict merge in place, right
  wins). Wove's `flatten` and `fold` were NOT added — `flatten` (167) and
  `chunk` (168) already cover them. Gate: `comp/tests/t35_helpermeth.n`.
- Arity-2+ **builtin method sends were broken on both targets** (never
  gated — t26 only exercised arity-1 dotted calls): the compile-time
  send→op specialization left the receiver in the arg slot (parse.rs now
  specializes arity-1 only; higher arities keep the Send and the runtime
  `uf_rot1` rotates), and the JS `__NKSB` rotate splice inserted the
  receiver one slot too high (index is now `length - n`, matching C).
  `"x" 'd.get` and `3 6 'l3.slice` now work everywhere.
- JS: `__NKMT` is now always emitted (possibly empty) — builtin-only
  programs (no user `@Type`) sent into an undefined table and died.

## 2026-10-16 — `for` over ordered collections + agent-skill template sweep

- `FOR` (16, 😃) — behavior change: the count slot takes an **ordered
  collection** (list / typed array / tensor) as well as a count. A
  collection pushes its ELEMENT per iteration (length captured at entry —
  growth inside the loop does not extend the run; empty → zero
  iterations); a count (int, or numeric string/float by content coercion)
  pushes the index as before. Dicts and bitmaps die ("expected a count or
  an ordered collection") — not ordered; `keys` + list-for covers dicts.
  Native: `uf_for_bounds` + per-iteration `uf_cidx`; JS mirror
  (`RT.forBounds`/`RT.forElem`). Inference fix that made it sound: the
  for-body index-slot Int pre-seed (register caching / typed reads) now
  fires only when the count is a compile-time literal — with a collection
  the bind receives arbitrary Cells and an Int-typed slot coerced string
  elements to 0. Gate: `comp/tests/t34_collfor.n` (list/array/string-count
  elements, empty, break, contained dict die).
- Agent skill template (`nk -s`) + opcode usage strings swept to the v16
  forms: callbacks are bare fn references (was `'label` — now the CALL
  form), `x@` removed (bare `x` loads; `SETV` usage now documents the
  pass-through), `_call` gone, `shell` destructuring is the positional
  `out# _# _#` bind (shell pushes one list), `_!`-as-discard removed from
  prose (label-param-only), `for` row documents count|coll. All worked
  examples re-verified against the current compiler.

## 2026-10-15 — polymorphic conditions (value or fn) on if / if_else / while

- `IF` (114) / `IF_ELSE` (115) / `WHILE` (116) — behavior change: the cond
  slot accepts a plain value **or** a fn reference. A value is tested once
  with truthiness; a fn cell (tag 22, static label ref or dynamic from a
  var) is called with arity 0 and its return tested — per iteration for
  `while` (a dynamic fn-cell cond was previously impossible on `while`,
  which required the cond as a ref but a *value* cond previously died
  "expected a fn"). A value cond on `while` cannot change between
  iterations: falsy never runs the body, truthy runs until `break`
  (`1 body while` forever idiom). Previously a fn cell as an `if` cond was
  itself tested (always truthy) — now it is called; no corpus program did
  that. While's cond test unified on truthiness (`uf_truthy`/`RT.truthy`,
  was a raw zero check) matching the SPEC's documented falsy set; the
  inlining analyses (inline `if`/`if_else`, the tail-if peephole) now skip
  static fn conds so they route to the generic emitters that call them
  (`while` inlining was already fn-only by pattern). Gate:
  `comp/tests/t33_polycond.n`.

## 2026-10-15 — inline-while cond semantics fixed (ret value vs store pass-throughs)

- t27 gate bug: section 7 spelled the fib loop `more cond2 while` — backwards;
  `while` takes `cond body →` (SPEC op 116), so the compiler treated the BODY
  as the cond. Native "passed" only by accident: the inline cond's trailing
  `ret 0` value-push was trimmed as a stray, so the loop tested the top store
  pass-through (`i` — equal to `i>0` for fib) instead of the cond's return
  value; with different store order the loop ran until stack overflow
  (pass-throughs accumulated, never popped). Source fixed to
  `cond2 more while`; both targets now agree on the reversed shape too (one
  iteration, `ret 0` tested).
- `gen.rs` inline while: the direct-cond peel now requires the cond emission
  to be a single data-stack push (store pass-throughs in a cond disable the
  peel); the trailing `ret <lit>` PushI trim is skipped when the cond range
  contains pass-through stores (`LocalSet`/`SetV`/`LocalSetI`), so the pop
  path tests the return value with the pass-throughs below it — matching the
  generic call path (RET drains the frame, pushes only the value); `K_WE`
  exits reset `cx->sp=_sp0` so a pass-through cond leaves no leftovers on
  loop exit. Web parity corpus now includes t27 (93 gates).

## 2026-10-15 — receiver-first method binding (`self`) + SEND frame fix

- Methods: the receiver now binds the **first** declared parameter
  (Python-`self` style — convention `self!`), extra arguments binding the
  remaining parameters in caller order below it; previously the receiver
  bound the last declared parameter. Declaration spelling changes from
  `scale: f! p!` to `scale: self! f!` (same call `2 'p.scale`). The
  synthesized `@Weave` methods (`check`/`run`/`del`/`add`) flip to
  receiver-first too. Gate: `comp/tests/t32_selfmethod.n`.
- Native SEND codegen bug fixed (pre-existing since methods landed): the
  dispatch jumped into the method body without pushing a local frame, so
  the method's parameter binds landed on the CALLER's local slots and
  clobbered its variables (any method taking params could corrupt caller
  state; e.g. `'iv.twice` overwrote the caller's slot-0 local). The Send
  arm now saves/bumps/restores `local_base` past the caller's live slots
  exactly like the Call arm — the JS target already did this, which is why
  the two targets disagreed. No opcode or syntax change.
- JS `to_json` parity fix (pre-existing): vector-op results (`array_map`
  & friends produce `{t:"v"}` cells) died "UNJSON: unsupported handle" —
  `unjsonW` now serializes them as element arrays (bitmaps still die),
  mirroring the C `HT_ARR`/`HT_TENSOR`/`HT_MAT` branch. Missing-parameter
  die messages now name the right parameter for receiver-first methods on
  both targets (the guard-offset→name mapping assumed the old full-reverse
  emission). Web parity corpus extended to t28–t32 (92 gates; t27 stays
  native-only — its while-continuation fn-cell path still gaps on JS).

## 2026-10-15 — editable weaves (`weave ... save`, the Weave struct) + `task` removed

- `WSAVE` (57, 🧶, `save`) — added (slot revived): ends a weave block and
  pushes a **Weave value** — an instance of the built-in `Weave` struct
  (fields: `tasks:dict`). The tasks dict is `{name -> [fn, inputs,
  count]}` over the DAG-node tasks.
- `WRUN_DYN` (58, `weave_run` — `tasks-dict → results-dict`) and `WCHK`
  (59, `weave_check` — `tasks-dict → order`) — added (slots revived):
  dependency-order execution (fanout spreads the single input's list)
  and validate+schedule, both dying with the task name on missing
  inputs and cycles.
- `TASK` (82) — retired: block-level labels in a weave block ARE tasks
  (`name:`, leading binds = inputs, `4 name:` = fanout). A task is a
  node iff every bind names a sibling (zero = source node); other binds
  make it a function task (callable, unscheduled). Corpus swept.
- Built-in `@Weave` methods synthesized when a TU saves a weave (a user
  `@Weave name:` wins): `check`, `run`, `del`, `add` (spec dict +
  receiver). Gate: `comp/tests/t30_edweave.n`.
- Nesting fixes found by t31_nestweave.n: `save w!` binds a shared var
  (a plain store after the task labels would be frame-local — task
  bodies in other frames couldn't read the weave); task-body label
  prefixing now only re-points quotes naming labels defined in the same
  body (`'recv.method` and cross-body refs pass through); the dynamic
  Kahn zero-initializes its state (a second `save` in one program
  reported phantom cycles on dirty heap).

## 2026-10-15 — `'` is the only call surface (`send` and `call` retired)

- `SEND` (128) — retired (slot `~128`, glyph removed): `'recv.method` is
  self-applying — the parser lowers the dotted quote to receiver load +
  selector + dispatch, and a bare `send` token is a lex error with the
  remedy. The method table, `@Type` declarations, built-in methods, and
  receiver-last binding are unchanged.
- `FNCALL` (25, `call`) — retired again (slot `~25`): `'x` on a variable
  holding a fn cell still lowers to load + dynamic call (the helper stays,
  unspellable; the cell's declared arity takes the stack below), and a
  bare `call` token is a lex error. `'` executes any function: label,
  variable, method, inline (`':`). Corpus `'recv.method send` spellings
  swept to `'recv.method` (one token cheaper per method call).

## 2026-10-15 — dynamic calls (`'x` on a variable) + `call`

- `FNCALL` (25, 📞, `call` — `args… fn → r`) — added (slot retired since
  v12): pops a fn cell and invokes it with the cell's own declared arity
  taking the stack below — the consumer-style calling convention with no
  list packing. Powers the `'x`-on-a-variable rewrite (`'` now applies
  whatever the name means: label → static call, variable → load + `call`;
  unambiguous by the one-name rule) and applies computed cells directly
  (`d "op" get call`). Wrong arity dies at the site naming the label;
  non-fn cells die with `expected a fn`; `try` contains both. The legacy
  `call`→`_call` lex alias is gone. Gate: `comp/tests/t29_fncall.n`.

## 2026-10-15 — anonymous functions (`:` / `':`) + `apply`

- `FNAPPLY` (41, 🤖, `apply` — `list fn → r`) — added (slot retired with
  ADDR earlier in v16, revived): spreads the list argument vector onto the
  stack and calls the fn cell; the cell's declared arity is the runtime
  contract. Powers the `':` form and applies var-held fn cells directly.
- New syntax `:` / `'`: — anonymous labels. `:` collects the one-line body
  through its load-bearing `ret`, pushes an anonymous fn cell at the site
  (`__qN` is unspellable), and hoists the body after the main flow so an
  adjacent callback consumer keeps the inline fast path, static arity
  check, and continuation frame-sharing. `':` appends `apply`. Dense: 🔖
  for `:`, CALL glyph + 🔖 for `':`. Leading param binds legal (they
  reload, so reuse needs no dup). Gates: `comp/tests/t28_anonfn.n`.

## 2026-10-15 — fn cells: code is a value (CALL re-spelled, ADDR retired)

- `CALL` (17, 🚄) — the text spelling is now `'label` (the `_call` keyword
  is a lex error with a remedy); dense is unchanged (glyph + label).
- `ADDR` (41) — retired (slot now `~41`, glyph removed): the quoted-address
  form was the only producer of raw code addresses. A bare label name is an
  implicit **fn** reference instead — `5 body for`, `xs pred filter`,
  `c b while` — pushing a fn cell (tag 22: code address, declared arity,
  name; static interning, GC-free, thread-safe). `--to-text` renders a
  legacy dense addr push as the bare label name.
- Consumer ops accepting a fn cell from the stack (was `*_addr` raw
  address): `if` (114), `if_else` (115), `while` (116), `for` (117),
  `filter` (125), `any` (126), `all` (127), `group_by` (164),
  `aggregate` (165), `array_map` (153), `array_reduce` (154),
  `file_each_line` (173), `file_fold_lines` (174), `file_split_lines`
  (175), `bfs` (182), `dfs` (183), `find_first` (184), `iter_map` (195),
  `iter_filter` (196), `try` (198), `retry` (199), `spawn` (200). The
  statically-seen callback keeps the inline fast path and static arity
  check; a dynamic fn cell (out of a var/container) gets the same arity
  contract enforced at runtime, dying at the site naming the label.
  `print` renders a fn as `<fn name/arity>`; `type_of` reports 22; fn
  cells are truthy and `to_json` rejects them.
- Scope rule: a label name may not also be a variable (assigning to one is
  a compile error); label param binds may shadow (weave task inputs name
  their dependency tasks). Gate: `comp/tests/t27_callable.n`.

## 2026-10-15 — built-in methods campaign (78 ops; behavior-preserving)

- 78 type-targeting built-ins are now automatic methods: their selectors
  exist in the send dispatch table (`'l.length send`, `'s.uppercase
  send`, …), organized by receiver type. The bare token stays the direct
  op call (identical code — the "super" form an override's body uses to
  reach the built-in). User `@Type` entries with the same (type key,
  selector) override the built-in for that type; other types keep it.
  The built-in fallback lives after the user table in the dispatch (a
  window-rotate + the existing helper, both targets). The bare stack
  selector `'name send` was removed — a selector without a named
  receiver has no dispatch; use `'recv.method send`. Label names may now
  share op mnemonics (method labels mangle to `Type.name`; ordinary
  labels matching an op are dead code, not a lex error). Gates:
  `comp/tests/t26_migrated.n` + updated `t25_methods.n`.

## 2026-10-15 — @Type methods + `send` (slot 128 revived; new syntax)

- `send` (128, 📡, `args… recv 'name → r`) — added: method dispatch on the
  receiver's type. `@Type label:` declares a method (dense 🔧TypeName);
  the label mangles `Type.name`, making methods send-only and
  collision-free against ordinary labels; one implementation per
  (type, name); any TU can extend any type, including built-in tags.
  `'recv.method send` is sugar for `recv 'method send` (dotted refs are
  valid only in send position). The receiver binds the last declared
  parameter; values below bind in caller order. The dormant SEND backend
  (method table, dispatch, scope/arity interplay) was finished: per-method
  arity in the table, scalar-tag keys, house-style miss errors, and a full
  JS-target mirror (`__NKMT` + `RT.sendKey`). Fixed along the way:
  `method_typekey` tag numbers were stale (str/chan/atom mapped wrong),
  the JS obj get/set bounds check compared byte offsets against slot
  counts (any field past the first died on the JS target only), and
  `_call`/`'` operands named like opcodes (e.g. libc `send` via FFI) were
  rejected as reserved — call/addr position is unambiguous, so mnemonic
  names are legal there again (imports resolve first, per the FFI aliasing
  design). Gate: `comp/tests/t25_methods.n` (both targets).

## 2026-10-14 — ret-operand @-sentinel boundary (fixed compiler bug, no opcode change)

- A `ret` operand beginning with a source-level sentinel immediate
  (`ret _size_of Pt`, `ret _offset Pt.y`, `ret _obj Pt`, `ret _cast Pt`)
  mis-parsed: the operand scanner treated every `@`-prefixed identifier as
  a statement boundary, so the `ret` was emitted *before* its operand and
  the body fell off the end (`body must end with ret`). The boundary rule
  now covers only the five internal rewrite sentinels
  (`@flush`/`@liststart`/`@dictstart`/`@listlit`/`@dictlit`); the
  `@sizeof:`/`@offset:`/`@objsize:`/`@cast:` tokens are ordinary operand
  tokens. Covered by the package fixtures (`comp/tests/pkgs/structlib`).

## 2026-10-14 — list reference semantics (behavior-only; opcode 63 unchanged)

- `append` (63, 🌌) — changed (behavior): lists grow their external buffer in
  place and the handle pushed is the same object that was consumed — growth
  previously re-allocated and returned a new handle, making
  `lst 42 append lst!` a mandatory re-store (and aliases silently diverged
  after a growth). All names bound to a list handle now observe appends; see
  SPEC "Reference semantics". Gate: `comp/tests/t24_refsem.n`.

## v15.1 — 2026-10-14 (uniform pass-through stores, `#` destructuring, vector coercion, alias retirement)

- Deep-branch inline-cap fallback — fixed (compiler bug, no language
  change): constructs the inlining analysis marks inlinable (suppressing
  their `PushAddr` operands) but emitted at inline depth ≥ 8 fell back to
  the generic call path without re-materializing the branch addresses —
  the interpreter popped garbage as a code address (SIGSEGV; `cat -t` in
  the GNU gates once transpiled elif chains grew past depth 8). The
  if/if_else/while/for/fold fallbacks now push the suppressed addresses
  so declining to inline preserves the stack contract. Gate:
  `comp/tests/t22_deepbranch.n`.
- Shared-var type inference — fixed (compiler bug, no language change): a
  shared var int-initialized at top level and later assigned a string
  (the C transpiler's `fr`/`rv` early-return protocol) committed as Int;
  reads cached through `uf_i` then parsed the string content instead of
  the value (`"A"` → 0), and downstream pointer arithmetic crashed (all
  six base64 gates). Poison (an opaque store into an evidenced shared)
  now propagates through reads — GetV of a poisoned or conflicted shared
  is opaque, so consumers stay Unknown and emit the generic Cell path.
  Gate: `comp/tests/t23_sharedpoly.n`.
- Empty-string numeric coercion — fixed (behavior, same opcodes): `""` and
  whitespace-only strings now coerce to 0 in numeric context (SPEC's
  numeric-context table has always said `0`; both runtimes returned NaN —
  parity could not see it since both agreed). Loose `eq` sees the 0 form
  (`"" 0 eq` → 1). Gate: `comp/tests/t21_strarith.n` (rows restored).

- String arithmetic coercion — changed (behavior, same opcodes): `add`/`sub`
  no longer run "char*" byte-offset pointer arithmetic on a tracked string
  operand (the undocumented prelude `uf_stradd` path); a string now coerces
  by content in numeric context exactly like `mul`/`div`/`rem` (`"3" 4 add`
  is 7; it previously returned a raw interior pointer). Pointer arithmetic
  is raw-pointer only (`malloc`/`buffer` data, FFI returns, `strstr`
  interiors), matching this spec's normative text. Read a tracked string's
  bytes with `get` (`s i get`). The JS target's string `ptrShift` emulation
  — and its shifted-string `type_of` crash — is removed with it; the JS
  libc `strstr` emulation's empty-needle fast path now returns a pointer
  view (`PS(base,0)`) like C's `char*` return instead of the bare string
  (the removed branch had been masking that gap). Gate:
  `comp/tests/t21_strarith.n`.

- `setv` (33, 🌆) — changed: stores pass through **everywhere** — a shared
  store now leaves its value on the hidden stack exactly like a local store
  (the v14/v15 shared-stores-consume asymmetry is removed; `x!` has one
  stack effect in every scope). Shared RMW (`x++`/`x+=`) already pushed its
  result and is unchanged.
- Destructuring — changed: bind runs after multi-return ops are **plain
  stores** (the v12 adjacency heuristic — `shell`/`try`/`retry`/
  `regex_match`/`scan`/`next` + any bind, `_call` + ≥2 binds — is removed).
  Destructuring is now the explicit `x#` (positional slot), `x#key`
  (dict key / obj field, identifier keys only, attached, ASCII `#` in both
  encodings), `_#` (discard slot). The run peeks the structure into a temp
  (the store passes through, so the structure **stays on the stack**),
  fetches each part via GET (dies loudly on non-container, OOB slot, or
  missing key/field — the old getq 0-fill of excess binds is gone), binds
  it, and drops the element; the run is depth-neutral. No new opcodes —
  the expansion is parser-synthesized from existing instructions.
- `_!` — changed: only a label/task parameter bind; a destructuring
  discard is `_#` (a stray `_!` is a compile error with the remedy).
- `consume` (83) — added (text-only, no dense glyph): consumes the top
  value. Slot 83 was retired in place as `ENDT` since v10; its reserved
  glyph is freed. Uniform pass-through stores need an explicit way to
  consume a leftover mid-expression (a store between argument pushes
  splices into the argument window) — the shared store's consume was the
  language's only sink. Named `consume` (not Forth's `drop`) to keep the
  ops-consume-their-inputs model.
- Known-output effects: code that relied on shared-store consume (e.g.
  consuming a prior op's residue) now sees the value remain; t06_vec's
  elementwise sums become the mathematically correct values (the old
  outputs consumed a stale for-loop count cell).
- Vector-op operand coercion — changed (behavior, same opcodes): a
  collection operand now **normalizes to a typed array at the op boundary**,
  restoring the "rules are the same for every op" invariant of universal
  coercion for the vector family. A list becomes a typed array (int
  elements stay int unless one forces float — float tag, non-integral
  numeric form, or no numeric form → NaN, mirroring scalar arithmetic; an
  element with no numeric form at all — dict/obj/chan/multi-element
  list/raw pointer — dies naming the index); a bitmap becomes the int array
  of its set-bit indices; a scalar or string operand becomes a one-element
  array by the scalar numeric table (`[1 2 3] sum` → `6` int, `[1 2 3]
  2 mul` → `[2,4,6]`, `"123" sum` → `123`). Affected: the reductions
  (`sum`/`mean`/`min`/`max`), `array_max`/`array_min`, the `scalar_*`
  comparison family, `array_map`/`array_reduce` (its float-only list
  special case is replaced — int lists now fold as int, matching arrays),
  `array_gather`/`array_where`, `array_argsort`/`array_search_sorted`,
  `sqrt` (elementwise on any collection operand), and the core
  `add`/`sub`/`mul`/`div` in all polymorphic forms. `array_get`/`array_set`
  stay raw (no validation, no coercion). Bitmap ops
  (`bitmap_and`/`bitmap_or`/`bitmap_not`/`bitmap_count`, and the mask slot
  of gather/where) coerce list/arr/tensor operands to bitmaps via element
  truthiness. Previously a list operand either died (`sum` etc.) or
  silently coerced to scalar `NaN` (core arithmetic) — the silent path is
  gone. Both targets byte-identical (die messages included); gate:
  `comp/tests/t20_veccoerce.n`. JS-target fix included: `sqrt` gained the
  elementwise array path it was missing (a latent native/JS divergence).
- `scalar_add` (128), `scalar_sub` (129), `scalar_mul` (130), `scalar_div`
  (131), `array_add` (132), `array_sub` (133), `array_mul` (134),
  `array_div` (135) — **retired**: they were parser aliases of the core
  `add`/`sub`/`mul`/`div` (identical handlers, identical semantics, no
  token saving), and the core ops' new operand normalization makes the
  distinction meaningless. Slots are `~128`..`~135`; their glyphs
  (😛 🚧 🤪 🌟 😜 🚨 🤫 🌠) are freed. Live count 204 → 196; glyphed
  count 201 → 193.

## 2026-09-20 (post-v15) — binary right shift

- `shr` (10, 🚃) — changed from unary shift-by-one to binary logical
  right shift by a runtime count, matching `shl`; counts outside 0..63 die.

## 2026-09-20 (post-v15) — fused-kernel generation: concat/slice regions

- Region kernels — changed: output assignments emit `precise float64_t`
  temporaries to forbid FMA contraction (the CPU path evaluates separate
  mul+add). Compilers that honor it keep results bit-identical; compilers
  that ignore `precise` for fp64 may contract anyway — documented as ≤2 ulp
  per element on long chains (SPEC "Elementwise region fusion"). Larger-size
  validation: matmul 4096 auto 1.16s vs cpu 11.9s (10×); blackscholes 256M
  1.69s/4.86s, 512M 3.34s/9.69s.

- Region fusion — changed: `concat` of two same-length region exprs fuses as
  a 2n-wide selector expression and the both-halves `slice` idiom (`x 0 n
  slice` / `x n n 2 mul slice`, shared scalar `n` == input length, runtime-
  guarded) fuses as a position shift; 2n intermediates never materialize or
  cross the host bus. blackscholes 32M: 4 regions / ~5GB staging → 1 region
  (1 input, 1 output); auto 0.83s vs cpu 1.12s (was 3.25s vs 2.04s).
- Region fusion — changed: literal-list binds inside a region are skipped
  opaquely; fold-callback bodies referenced only from the unrolled region no
  longer promote operands to live-outs; empty-stack mid-statement stops fall
  back to the last clean bind boundary; trailing no-op Flushes no longer end
  regions. The CPU fallback loop uses the same expressions (this is why the
  per-benchmark CPU column also got faster).
- No opcode or encoding changes; no source changes required.

## v15 — 2026-09-20 (implicit loads + dense tag glyphs, this changeset)

- `getv` (34, 😆) — changed: source syntax is now a **bare name** (implicit
  load) in both encodings; the `<name>@` varget suffix and its glyph-suffix
  spelling are removed (lex error with migration hint). Slot and semantics
  unchanged.
- Dense label definitions — changed: a bare v-run no longer defines a label
  (bare v-runs load variables); dense label definitions are `name` + 🏷
  (U+1F3F7, single-token). Text keeps `name:` as-is.
- `_size_of`/`_offset`/`_obj`/`_cast` struct-name immediates — changed: dense
  spelling is now a dedicated tag glyph + ASCII name (📏 name, 📍 name.field,
  📦 name, 🎭 name; all single-token, U+1F4CF/U+1F4CD/U+1F4E6/U+1F3AD),
  replacing the v14 `@sizeof:`-style sentinel idents. `@` no longer appears
  in any encoding; `@`-prefixed source tokens are lex errors (also closing
  the text-mode fallthrough that let hand-written `@flush`/`@liststart`
  reach the parser).
- Macros vs variables — changed: bare-name resolution is sentinel → macro →
  implicit load; storing into a macro's name is a compile error.
- Dense `name++`/`name+=` — fixed: the dense lexer now accepts the RMW
  suffixes the emitter writes (previously emitted dense could not re-lex).

## v14.1 — 2026-09-20 (strictness + casting, this commit)

- `strict` (215, 🔒) — added: postfix compile-time marker that makes the
  value reject all implicit coercion from then on, with static contagion
  through variables, ops, calls, and callbacks.
- `loose` (216, 🔓) — added: postfix compile-time marker removing strictness
  from a value; only an explicit `loose` clears it, contagion re-applies.
- `cast` (217, 🔁) — added: dynamic postfix cast `[v type] → v'`, the
  explicit form of universal coercion (parses strings for `int`/`float`,
  renders for str tag 9, checks struct ids ≥1000), always legal on strict
  values.
- `_cast` (27, 😅) — changed: the immediate now accepts all static-castable
  types — `int`/`float`/`ptr`/`byte` convert raw C-style (struct names keep
  the checked downcast) — and literal operands fold at parse time.
- Every implicitly-coercing op (`add`, `eq`, `format`, `if`, vector family,
  …) — changed: consuming a strict operand is now a compile error naming the
  op and remedy; runtime behavior is unchanged.

## 2026-09-19/20 — performance era (87f87d8..456bd48)

- `field_int`/`field_float`/`field_byte` — changed (456bd48): inlined as
  typed C reads instead of allocating intermediate cells.
- `file_split_lines` — changed (31f40c8): falls back to `getline` on pipes
  and stdin where mmap is impossible.
- `field_get`-style field splitting — changed (e5159ed): single-character
  separators split via `memchr`.
- `dict` (open-addressing table) — changed (5f33c1b): grows from cap 64 by
  4× to cut rehashing.
- `get`/`set` on int-keyed dicts — changed (5281af3): integer-key hash fast
  path used by BFS-style workloads.
- typed-array `get`/`set` — changed (235a8fa): specialized int-array
  element access in hot loops.

## v14 — 2026-09-19 (87f87d8)

- `setv`/`getv` (33/34, `x!`/`x@`) — changed: plain names assigned at a
  TU's top level now declare shared variables backed by atomic seqlock
  cells (snapshot reads, atomic `x++`/`x+=`), replacing v13 `^` globals.
- `x++` / `x+=` — added as sugar: expand to atomic read-modify-write on
  shared variables and to add/store on locals.

## 2026-09-19 — modern-era additions (6cc009d, "gnu transpiling working")

- `pow` (13, 🪔) — added: C/Python power, coercing operands, returns float.
- `sqrt` (14, 🪑) — added: coerced square root, elementwise on arrays.
- `lte` (15, 🪒) / `gte` (22, 🪐) — added: coerced comparisons, NaN → 0.
- `shutdown` (24, 🪫) — added: sets a weave's drain flag for graceful
  task-graph shutdown.
- `cap` (86, 🌑) / `caps` (87, 😑) — added: sandbox capability query and
  full capability report (never sandbox-gated themselves).
- `transpose` (214, 🔀) — added: swaps rows/cols of a 2-D tensor.

## v13 — 2026-08-08 (9902c39; spec cba9516)

- No opcode-table changes: v13 rebuilt calling (label parameters,
  `ret expr`, stack draining at every call boundary) around the same ops.
- `endt` (83) — retired: task bodies now end with an explicit `ret`, so the
  end-task marker lost its mnemonic.

## v12 — 2026-08-08 (915f9a7)

- `structural_equal` (212, 🥡) — added: strict equality (===), types and
  values must match.
- `structural_not_equal` (213, 🥢) — added: strict inequality (!==).
- `dup`/`ovr`/`drop`/`swp`/`pick` (slots 1–5, now `~1`–`~5`) — retired:
  named variables replace stack shuffling; any use is a compile error.

## 2026-08-07 — `_`-prefix and script convenience (a6e7bf0)

- All immediate-operand mnemonics (`_lit`, `_call`, `_addr`, `_syscall`,
  `_str`, `_size_of`, `_offset`, `_obj`, `_cast`, `_array`, `_tensor`) —
  changed: text mode now `_`-prefixes compile-time-immediate ops so they are
  visible at a glance; identifiers may no longer start with `_`.
- `has_args` (207, 🥛) — added: 1 when argv has more than one element.
- `arg_index` (208, 🥜) — added: argv[idx] parsed as an integer.
- `sort_keys` (209, 🥝) — added: dict keys + sort fused.
- `top_n` (210, 🥞) — added: top-n `[key value]` pairs by value descending.
- `range_reduce` (211, 🥘) — added: fold over range 0..count via a label.
- `field_inc` (189, 😪) — added (replacing `FCOUNT`): dict[field] += 1 with
  no string allocation.

## v11 — 2026-08-07 (7c27eed)

- No opcode-table changes: v11 introduced per-call local frames and
  register-cached `x!`/`x@` locals beneath the existing op set.

## 2026-08-07 — direct array access (b5afeb2)

- `array_get` (185, 😩) — added: direct typed-array read without handle
  validation.
- `array_set` (186, 🛀) — added: direct typed-array write.
- `field_slice` (179, 🤶) — added: zero-alloc field substring.
- `field_byte` (180, 🌮) — added: single byte from a field, no allocation.

## 2026-08-06 — file fields, conversions, entry (854b63a)

- `file_split_lines` (175, 🤵) — added: streaming split of a file or pipe
  into numeric fields.
- `field_get` (176, 🌬) — added: zero-copy field view of the current line.
- `field_int` (177, 😧) — added: parse a field directly to int.
- `field_float` (178, 🚾) — added: parse a field directly to float.
- `field_add_to` (188, 🌰) — added: dict[field] += amount without
  allocating the key.
- `add_to` (187, 🤸) — added: dict[key] += amount, missing keys start at 0.
- `parse_int` (202, 🛍) — added: strtoll base-10 string→int.
- `parse_float` (203, 🥀) — added: strtod string→float.
- `format_int` (204, 🌴) — added: int→decimal string.
- `format_float` (205, 😮) — added: float→decimal string.
- `remove` (152, 🌦) — added: dict key removal via tombstone.
- `entry` (206, 🛎) — added: marks the program entry point (implicit jump
  from pc 0).
- `jmp`/`jz`/`je` — removed (v10.1): structured control flow replaces raw
  jumps; any use is a compile error.

## v10 — 2026-08-06 (a201978, modular compiler)

Arithmetic & logic:
- `div` (104, 😕) — added: division, int truncates toward zero, b=0 dies.
- `rem` (105, 🚚) — added: C remainder, sign follows the dividend.
- `eq` (106, 🤤) — added: loose equality coercing per universal rules.
- `lt` (107, 🌙) / `gt` (108, 😖) — added: numeric or lexicographic compare.
- `not` (109, 🚛) — added: 1 when the value is falsy.
- `or` (110, 🤥) / `xor` (111, 🌚) — added: integer-only bit ops that die
  on floats/pointers.
- `bnot` (113, 🚜) — added: integer-only bitwise complement.

Structured control flow (compiler-resolved):
- `if` (114, 🤦) — added: call a body label when the condition is truthy.
- `if_else` (115, 🌛) — added: transfer control to one of two body labels.
- `while` (116, 😘) — added: loop calling cond/body labels until cond is 0.
- `break` (117, 🚢) / `continue` (118, 🤧) — added: loop exit/next
  iteration, compile errors outside loops.

Container protocol & sequences:
- `get_or_zero` (119, 🌜) — added: container get that returns 0 on absence.
- `contains` (120, 😙) — added: membership test across containers.
- `orelse` (121, 🚣) — added: first value if truthy else the second.
- `keys` (122, 🤨) — added: dict keys or obj field names.
- `range` (123, 🌝) — added: list of ints in [start, stop).
- `sort` (124, 😚) — added: stable Timsort of lists and arrays.
- `filter` (125, 🚦) — added: keep elements whose predicate is truthy.
- `any` (126, 🤩) / `all` (127, 🌞) — added: short-circuit predicate
  existential/universal over a list.
- `append` (63, 🌌) — renamed from v0 `APPEND` to `PUSH`-style list append
  returning the possibly-realloced handle.
- `group_by` (164, 🌩) — added: group a list into a dict of lists by key
  function.
- `aggregate` (165, 😤) — added: map each group's value-list through a
  function.
- `unique` (166, 🚶) — added: O(n) first-occurrence dedup via dict.
- `flatten` (167, 🤳) — added: flatten one level of nesting.
- `chunk` (168, 🌪) — added: split a sequence into fixed-size pieces.

Vector ops (typed arrays/tensors):
- `scalar_add`/`scalar_sub`/`scalar_mul`/`scalar_div` (128–131) — added:
  broadcast a scalar across an array.
- `array_add`/`array_sub`/`array_mul`/`array_div` (132–135) — added:
  elementwise array arithmetic, shape-checked.
- `array_max` (136, 😝) / `array_min` (201, 😭) — added: elementwise
  min/max blend.
- `scalar_eq`/`scalar_lt`/`scalar_gt`/`scalar_gte`/`scalar_lte` (137–141) —
  added: array-vs-scalar comparisons producing bitmaps.
- `bitmap_and`/`bitmap_or`/`bitmap_not`/`bitmap_count` (142–145) — added:
  bitwise set operations over dense u64 bitmaps.
- `array_gather` (146, 🤮) — added: keep elements whose bitmap bit is set.
- `sum` (147, 🌥) / `mean` (148, 😠) / `min` (149, 🚬) / `max` (150, 🤯) —
  added: array reductions (empty → 0 for sum, dies for the others).
- `array_map` (153, 😡) — added: elementwise label application.
- `array_reduce` (154, 🚲) — added: generic label-fold with an initializer.
- `array_argsort` (169, 😥) — added: stable indices that would sort.
- `array_search_sorted` (170, 🚹) — added: binary-search insertion point.
- `array_where` (171, 🤴) — added: bitmap-selected blend of two arrays.

Time, bloom, script I/O:
- `now` (155, 🤰) — added: CLOCK_REALTIME nanoseconds.
- `parse_time` (156, 🌧) / `format_time` (157, 😢) — added: strptime/
  strftime (or "unix") time conversion.
- `bloom` (158, 🚴) / `bloom_add` (159, 🤱) / `bloom_test` (160, 🌨) —
  added: double-hashed FNV-1a bloom filter.
- `read_file` (161, 😣) — added: whole-file read, dies when missing.
- `write_file` (162, 🚵) — added: create/truncate write, dies on error.
- `argv` (163, 🤲) — added: program argv as a list of strings.

Large-data & graph ops:
- `mmap` (172, 🌫) — added: read-only zero-copy string, GC-unmapped on
  sweep.
- `file_each_line` (173, 😦) — added: call a label per line, stop early on
  a falsy return.
- `file_fold_lines` (174, 🚼) — added: streaming reduce over file lines.
- `file_match_lines` (181, 😨) — added: spawn a producer streaming
  regex-matching lines into a chan.
- `bfs` (182, 🚿) / `dfs` (183, 🤷) — added: graph traversal in
  visit order via a neighbors label.
- `find_first` (184, 🌯) — added: BFS with early exit returning the first
  match.

JSON, iterators, containment, threads:
- `parse_json` (190, 🛁) / `to_json` (191, 🤹) — added: JSON text ⇄ values.
- `iter` (192, 🌱) — added: single-use mutable cursor over any collection.
- `next` (193, 😫) — added: `[value, more]` step of an iterator.
- `collect` (194, 🛋) — added: drain an iterator into a fresh list.
- `iter_map` (195, 🤽) / `iter_filter` (196, 🌲) — added: lazy iterator
  transform/selection.
- `file_emit` (197, 😬) — added: stream any iterable to a file one item per
  line.
- `try` (198, 🛌) / `retry` (199, 🤾) — added: error containment returning
  `[result, ok]`, with a retry count.
- `spawn` (200, 🌳) — added: run a label on a detached thread, returning a
  cap-1 chan whose dequeue joins.

Strings & regex:
- `regex_match` (90, 🤠) — renamed from v0 `RX`: embedded-backtracking
  first match returning group strings.
- `regex_replace` (91, 🌓) — renamed from v0 `RXSUB`: replace all with
  `\1`..`\9` backrefs.
- `regex_split` (92, 😒) — renamed from v0 `RXSPLIT`: split between matches,
  empty matches skipped.
- `glob_match` (93, 🚗) — added: fnmatch-style pattern test.

## v0 — 2026-08-06 initial commit (9c0915f, single-file compiler)

Core stack, memory, and I/O:
- `_lit` (0, 🌀) — added: compile-time literal (number or type id).
- `add`/`sub`/`mul` (6–8) — added: coercing arithmetic.
- `and` (9, 😂) — added: coercing bitwise and.
- `shr` (10, 🚃) — added: arithmetic shift right by one.
- `inc` (11, 🤑) / `dec` (12, 🌃) — added: coercing ±1.
- `for` (16, 😃) — added: counted loop pushing the index per iteration.
- `_call` (17, 🚄) — added: call a label.
- `ret` (18, 🤒) — added: return from a call.
- `_obj` (19, 🌄) — added: allocate a struct instance.
- `get` (20, 😄) / `set` (21, 🚅) — added: polymorphic container access.
- `array` (23, 🤓) — added: typed array allocation.
- `copy` (26, 🌅) — added: deep copy.
- `_cast` (27, 😅) — added: checked struct downcast (extended to scalars in
  v14.1).
- `macro` (28, 🚆) — added: token macro definition.
- `tensor` (29, 🤔) — added: 64-aligned tensor allocation.
- `setv` (33, 🌆) / `getv` (34, 😆) — added: variable store/fetch (globals
  then; shared atomics in v14).
- `_str` (35, 🚇) — added: string literal push.
- `concat` (36, 🤕) — added: tag-dispatched concatenation.
- `format` (37, 🌇) — added: printf-style string builder.
- `buffer` (38, 😇) — added: raw untracked buffer.
- `copy_memory` (40, 🚉) — added: raw memory copy.
- `_addr` (41, 🤖) — added: push a label's code address (`'label`).
- `load` (42, 🌈) / `store` (43, 😈) — added: raw memory read/write.
- `_size_of` (44, 🚊) — added: compile-time type size.
- `_offset` (45, 🤗) — added: compile-time Struct.field offset.
- `struct` (46, 🌉) — added: struct layout directive.
- `malloc` (47, 😉) / `free` (48, 🚌) — added: raw untracked allocation.
- `_syscall` (49, 🤘) — added: syscall by number.
- `gc` (50, 🌊) — added: force a full mark-sweep collection.
- `import` (51, 😊) — added: unprototyped C function binding.
- `export` (52, 🚍) — added: export a label to a C symbol.
- `extern` (53, 🤙) — added: global C symbol address.
- `print` (54, 🌋) — added: type-aware recursive print.
- `scan` (55, 😋) — added: fscanf-style stdin parse.

Containers & channels:
- `dict` (56, 🚐) — added: open-addressing FNV-1a hash map.
- `list` (62, 🤚) — added: growable cell vector.
- `pop` (64, 😌) — added: pop the last list element.
- `channel` (65, 🚑) — added: bounded blocking MPSC ring.
- `enqueue` (66, 🤛) / `dequeue` (67, 🌍) — added: channel send/receive.
- `close` (68, 😍) — added: close a channel.
- `atomic` (69, 🚒) — added: atomic i64 cell.
- `atomic_get` (70, 🤜) / `atomic_set` (71, 🌎) — added: atomic load/store.
- `atomic_add` (72, 😎) — added: atomic fetch-add.
- `cas` (73, 🚓) — added: compare-and-swap.
- `type_of` (74, 🤝) — added: runtime tag.
- `length` (75, 🌏) — added: generalized length.

Modules & directives:
- `use` (78, 😏) — added: link a module and load its binding manifest.
- `mod` (79, 🚔) — added: translation-unit name.
- `pub` (80, 🤞) — added: export a label across translation units.
- `weave` (81, 🌐) / `task` (82, 😐) / `run` (84, 🤟) — added: static task
  DAG construct with fanout workers.

Shell:
- `shell` (85, 🌑) — added: /bin/sh -c returning `[out, err, status]`.
- `shell_stream` (88, 😑) — added: stream a command's stdout lines into a
  chan.
- `execute` (89, 🚖) — added: exec without a shell from an argv list.

Strings:
- `split` (94, 🤡) — added: literal-separator split (destructive).
- `join` (95, 🌔) — added: list to string with a separator.
- `slice` (96, 😓) — added: Python-semantics slice.
- `find` (97, 🚘) — added: first substring index, −1 on miss.
- `replace_all` (98, 🤢) — added: literal replace all.
- `trim` (99, 🌕) — added: strip whitespace both ends.
- `uppercase` (100, 😔) / `lowercase` (101, 🚙) — added: ASCII case fold.
- `starts_with` (102, 🤣) / `ends_with` (103, 🌘) — added: affix tests.

Retired at v10 (removed in a201978):
- `SEND`, `IDX`, `SETI`, `VEC`, `PIN`, `UNPIN`, `BUFPTR`, `DGET`, `DPUT`,
  `DDEL`, `DCOUNT`, `DKEYS`, `FIELDS`, `METHOD`, `SHX`, `RX`, `RXSUB`,
  `RXSPLIT`, and the v0 `APPEND` — replaced by the uniform container
  protocol, the v10 string/regex set, and structured concurrency.

Retired at v10.1 (removed in 854b63a):
- `jmp`, `jz`, `je` — structured control flow (`if`/`if_else`/`while`/`for`)
  replaces raw jumps.

Retired at v12 (915f9a7, slots now `~1`–`~5`):
- `dup`, `ovr`, `drop`, `swp`, `pick` — named variables replace stack
  shuffling.
