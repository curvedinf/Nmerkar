# Extensions system + Uruk framework

## Active session objective — 2026-12-29 (final review remediation)

- **Objective:** resolve the final Uruk review findings R1–R13 while preserving the earlier U-1–U-7 remediation and unrelated work, then publish and verify CI.
- **Acceptance authority:** `extensions/uruk/Nmerkar-Uruk.md`, `SPEC.md`, and the repository gates in `AGENTS.md`; no acceptance may be weakened.
- **Current candidate:** work directly on `main` at `9b0a519` with uncommitted remediation; publication to `origin/main` was authorized, but the pre-commit security gate still applies.
- **Status:** the R1–R13 implementation and regression fixtures are present. Full Uruk acceptance (including browser and review gates), compiler/unit/snapshot/runtime/conformance/package/transpiler/GNU gates, and JS parity have passed on the current candidate. Builder home and scratch prefixes were redacted from the generated WASM under the recorded one-time disposition; privileged separate-UID switching remains unverified because root is unavailable. An unrelated unstaged `README.md` modification must remain untouched.
- **Next concrete action:** commit only the Uruk remediation, its build/security documentation, generated web bundle and scratch notes, push, and confirm Build and Unix QC for the pushed commit.

## Prior session objective — 2026-12-28 (resumed)

- **Objective:** implement all features in `extensions/uruk/Nmerkar-Uruk.md`.
- **Acceptance authority:** that proposal, especially “Implementation and acceptance”, plus the repository gates in `AGENTS.md`.
- **Constraints:** document behavior changes in `SPEC.md`; verify actual entrypoints; preserve unrelated work in future scoped tasks. The current full pending tree was explicitly authorized for publication to `origin/main`; the security dispositions are in `security-policy.md`.
- **Checkpoints:** pre-change sources are in ignored `agents/tmp/uruk-full-backup-20261228/`; the integrated baseline is `agents/tmp/uruk-full-integration-20261228/`; cancelled partial work is in `agents/tmp/uruk-partial-cancelled-20261228/`.
- **Implemented and verified:** native host/templates/actions/revisions, durable single-label and saved-Weave jobs, leases/retries/recovery/cancellation/schedules/SSE, exact int64 transport, label-table calls, compile-time template diagnostics, callable client modules and CLI, durable model rows with atomic model/job commits, receiver-method tickets, typed action/worker boundary checks, single-invocation supervised requests/workers with deadline rollback, per-item fanout, action schemas and control-only numeric decoding, URL-encoded form decoding, producing-schema checks for ticket results, strict-by-default route/action/worker/show/Weave boundaries, synchronous `on … apply`, bounded prestarted invocation pooling, parent-mediated apply, per-action direct/saved-Weave job grants, path-scoped event authorization, memory-budget rollback, and the full `nk uruk test` acceptance runner. Dynamic fn-cell and saved-Weave input contracts now fail closed when incomplete; literal and typed graph inputs are inferred, and adverse direct/supervised coverage is included.
- **Remaining:** successful privileged separate-UID switching remains unverified because root is unavailable (`sudo -n` requires a password); the unprivileged fail-closed identity gate passes. The GNU `tr` behavior gate also fails identically on pristine `HEAD` and is unrelated to this work.
- **Next concrete action:** if root access becomes available, run the privileged UID-transition integration test; otherwise retain the documented limitation. No further Uruk code action is pending.

## Objective and authority

User prompt (2026-12-20, verbatim decisions): "Naming collisions: lets have a
namespaced secondary op-path that every extension op has automatically, but
keep it first-come-first-served otherwise. Capability taxonomy: that works.
nks/native fragments: i don't like "mods" it makes it sound like a game. Use
"extensions" or similar. Yes, the compiler should load c fragments; this
system should allow a dev to mess with the entire internals with all access.
Implement this and then for the first use of this extensions system, create
this framework: '[redacted local path]/Nmerkar-Uruk.md'". Scope answer:
"Whole document" (everything in the proposal, milestone by milestone, for as
long as it takes). Location: `extensions/uruk`, keep `mods/` for FFI
manifests.

Authoritative requirements: `extensions/uruk/Nmerkar-Uruk.md` (verbatim copy
of the user's proposal; sections cited below by heading). The approved
extensions design is the proposal in this session's history; its binding
decisions are restated under "Decisions" so nothing depends on the history.

## Contract

- Extensions are source, never objects: a manifest plus C and JS fragments
  that the compiler inlines after/into the runtimes. A C fragment is
  compiled into the same translation unit as the runtime and may use all of
  its internals (no restricted API).
- Every extension op has a namespaced secondary spelling automatically.
  Bare names are first-come-first-served in `use` order; a core op name
  cannot be shadowed.
- Capabilities stay the closed eight; an extension op declares one or none.
  `use` keeps its existing gating (`ffi.use`, per-module allow/deny, package
  grants, `NK_CAP_CEILING`).
- The term is "extension" (never "mod" for this system). Search path
  `./extensions`, `~/.nk/extensions`, `$NKEXTPATH`. `mods/` is unchanged.
- Uruk lives at `extensions/uruk` as the first extension: its 15 mnemonics
  (`model page public me api serve read write show action html on job input
  every`) come only from `use "uruk"`.
- All existing gates stay green after every milestone (AGENTS.md "Testing").
- No Git commits without the user's say-so. The user's in-flight transpiler
  files stay untouched.

## Milestones (status: planned / in progress / verified / blocked)

1. Extensions system in the compiler — VERIFIED 2026-12-20
   (`agents/tmp/ext-backup-m1`). `comp/src/ext.rs`; manifest `<name>.nkext`
   (`link`, `op <name> <pops> <pushes> [cap= coercing js=no usage "..."]`,
   `c{ }` / `js{ }` fragments closed by brace depth); bare names
   first-come-first-served per file in `use` order, `ext.name` always;
   registry overlay behind `ops::by_helper`; runtime gate emitted at call
   sites; JS fragments injected at two anchors in the runtime closure;
   dense lexer accepts `a.b`. Proof: oracles byte-identical (210/105);
   conformance 142 (8 extension rows, `comp/tests/exts/{fixture,fixture2}`
   via NKEXTPATH); QC checks both gates; 115 unit tests. Not yet in the
   SPEC: `callback=`/`callback-op` flags are parsed but label invocation
   arrives with milestone 2. The wasm build loads no extensions.
2. Extension runtime API — VERIFIED 2026-12-20. The runtime was already
   re-entrant from native code: `uf_call_fn` (fn cell → call; frame size
   from `nk_spawn_frame`), `uf_try_once` (contained; new `uf_die_last()`
   keeps the message), the spawn thread pattern (`ctx_new`,
   `uf_gc_worker_enter/leave`), `Ring` channels. Documented as SPEC
   "Extensions" → "Running Nmerkar code from a fragment"; the
   `callback=`/`callback-op` manifest flags are verified through the arity
   and strictness passes. Fixture ops `call0` (both targets), `safe`,
   `spin`, `err`, `each`. Also fixed here: label hoisting bailed out on an
   anonymous function in the main flow (pre-existing; a labels-first file
   ran inside its first label). All 105 C digests re-recorded (runtime
   buffer); t32's three digests (hoist fix).
3. Uruk host core (single process) — VERIFIED 2026-12-20
   (`agents/tmp/ext-backup-m3`). `extensions/uruk`: `uruk.nkext`, C
   fragments `core.c store.c jobs.c http.c page.c template.c labels.c`,
   the browser runtime `client.js` (an asset). Eleven ops (`model page api
   public me action show read write html serve`); routes with captures;
   sessions; a model store with revisions and the owner rule; contained
   handlers; server-rendered templates with a data block; POST actions; the
   JSON of shown values. SPEC "Uruk". Proof: `extensions/uruk/tests/`
   — `host.sh` (77 checks: the note editor over real HTTP; also under the
   address sanitizer with LeakSanitizer and a collection at nearly every
   request), `template.sh` (50: every destination, the escapes,
   containment), `browser.sh` (36: the editor in a headless Chrome through
   the DevTools protocol). The host is 3,260 lines. Repository gates green at this point: 117 unit
   tests, oracles 210/210 and 105/105, conformance 147, QC, package gate,
   runtime check, transpiler 23, JS parity 100. Not in this milestone:
   `on`/`job`/`input`/`every`, tickets, patches, calls into application
   labels from templates (`labels.c` is a stub), build-time checks,
   durability.
4. Uruk jobs: `on`/`job`/`input`/`every`, named pools, tickets and their
   receiver methods, saved weaves, fanout, multi-terminal dicts, the event
   stream, the browser runtime (hydration, listeners, patches,
   `$x.pending/ready/error`). Proof: end-to-end test of the editor's flow.
5. Uruk compile-time work: build plan (routes, actions, models, templates,
   shown names, worker signatures), template binding checks, client module
   emitter, strict-by-default at boundaries, `nk uruk dev/build/explain`.
6. Strictness compiler work ("Compiler work required"): operation coverage
   (`split`, `slice`, `format`), strictness across weave task boundaries.
7. Durable execution: SQLite ledger, leases, retries, operation keys,
   transactions, recovery ("Durable execution and recovery").
8. Sandbox and supervisor ("Server sandbox"): `nks --policy pure` children,
   typed channel, budgets, process pool, Linux isolation.
9. Exactness and versions ("One contract from input to display"): i64
   tagging, contract versions, decoders; `nk uruk test` running the
   "Implementation and acceptance" table.

## Decisions of milestone 3 (the proposal leaves these open)

- **Everything a request runs is contained.** A handler through
  `uf_try_call`, the host's own runtime work through `uf_try_host` (new),
  the whole request under one containment. A `die` outside both ends the
  process; a malformed JSON body did. Protects: `host.sh` section 3.
- **The store keeps no cell of the collector's.** Its values are the host's
  memory, copied in on `write` and out on `read`. The collector does not
  traverse pinned objects, so the first store (pinned maps) held strings
  that were swept. Protects: both HTTP suites at a 64 KiB threshold under
  the sanitizer, leak detector on.
- **Collector safe points.** The host counts its own regions: the last one
  out collects when the threshold has been crossed, and the accept loop
  collects when idle. Known limit, the runtime's rule: requests that
  overlap forever never reach a safe point.
- **Revisions are tracked per session.** The document: "the host tracks
  the read … by row and revision" and the browser "sends just
  {"draft":…}". A write runs against the revision the request began with;
  reads update what a successful request leaves in the session. Failure
  mode: two tabs of one session — the older view can become the tracked
  revision again, and the next save is a 409 (never a lost update).
- **A record that does not exist yet** reads as its field's empty value and
  is created by the first write, at revision 1. Ids are positive integers
  the application chooses; there is no key generator (the proposal has
  none). First writer owns.
- **An action's exposure is discovered when a page renders** and fails
  closed before that, per process. Milestone 5's build plan replaces it
  with a table.
- **Failure versus refusal.** A handler's failure is 500 and its message
  stays in the log; a refusal (4xx) carries its message to the client.
- **Template grammar.** Expressions are call syntax only (`gt(n, 3)`, not
  `n 3 gt`); `{{` and `}}` are literal braces; `textarea`, `title` and
  `option` are text elements; `script` and `style` verbatim; a binding
  with spaces must be quoted. A template is a Nmerkar string, so it holds
  no double quote.
- **JSON.** Shown values are emitted in show order by the host; nested
  maps keep the runtime's order.
- The store is memory until milestone 7's ledger.

## Open questions for the user

1. Per-session revision tracking or a token per page instance (two tabs)?
2. May any signed-in principal create an absent row of an owner model
   ("first writer owns"), and how are new ids chosen without a generator?
3. Template expressions as call syntax only — or should postfix
   (`{n 3 gt}`) be accepted too?

Recorded earlier, still open: a strict value as a `while` cond is not
rejected (SPEC gap); the GPU code path has no output oracle; the runtime
parameter guard has no end-to-end gate.

## Acceptance claims

The 20-row table in "Implementation and acceptance" is the acceptance list;
each row maps to a check under milestone 9 unless an earlier milestone
proves it. Proven by milestone 3 (row numbers in table order): 10, 11, 12,
13, 16, 18 (the browser suite); the second sentence of 3 and the host half
of 14 (`host.sh`); the read and the action of 17 (`host.sh`). Partly: the
first sentence of 3 and the compiler half of 14 hold at render time until
milestone 5 makes them build errors; the subscription of 17 is milestone 4.

## Current state

Milestones 1-3 verified. Next action: milestone 4 — `on`, `job`, `input`
and `every`, pools, tickets and their receiver methods, the event stream,
`$x.pending/ready/error` and patches in `client.js`; start from the
document's `proofread` weave ("What the scheduler knows") and extend
`browser.sh` with the editor's pending `issues`.
