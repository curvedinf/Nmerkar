# AGENTS.md — Nmerkar

Nmerkar: a language based on a managed hidden stack, compiled to C then native via `cc`; the same source can also be compiled to JavaScript via `nk --emit-js` for in-browser execution (SPEC "JavaScript target"). Designed for LLM-authored scripts (low token count, fast, reliable). Current revision is **v16.2** — adds the **inline-tools quartet**: `walk` (`root pattern → list` recursive file listing, capability `fs.read` only — no `proc`/`find` needed for directory work; revived slot 1, glyph 🐾), the `shell` **argv list form** (`["echo" "hi"] shell` execs argv directly — no `/bin/sh`, no quoting), **label-placement independence** (top-level label bodies are hoisted behind the main flow, so `pc 0` is always main and helpers may be defined before or between main statements), and the CLI flags `-e/--eval` (explicit inline source) and `--allow CAPS` (human capability grant for one invocation; `--sandbox` tightening still wins); plus GC-root fixes (large shell output and collection iteration no longer segfault) and workspace `~` expansion to `$HOME`. v16.2 also glyphs the last text-only ops — every live op now has a dense glyph (walk 🐾, consume 🍴, cap 🔑, caps 📋). v15.2 added **@Type methods with `send` dispatch** (SPEC "Methods": data-owned processes, per-type method namespaces, `'recv.method` sugar, receiver-first `self` binding) and the package system: schemed `use` sources (`gh:`/`https:`/`path:`) with `:` namespacing under use aliases, per-use-site capability grants (zero by default, compile-gated) plus the `NK_CAP_CEILING` runtime ceiling, `.nk/lock` + approvals with Ed25519 publisher signing, tool bins compiled at install with `nk run` policy ceilings, and the `nk install`/`tools`/`pkg` command family (SPEC "Packages"; backward compatible — bare `use "name"` local mods unchanged). Not backward compatible with v15 (stores pass through everywhere — shared stores no longer consume, one stack effect per token in every scope; destructuring is explicit `x#`/`x#key`/`_#` — a `!` bind after any op is a plain whole-value store, and the structure stays on the stack; new text-only `consume` op discards a leftover). Not backward compatible with v14.1 either (bare names are implicit loads — the `@` varget suffix is gone; dense label defs need the 🏷 marker; dense struct immediates use the 📏 📍 📦 🎭 tag glyphs, see SPEC "Names, labels, and variables" and "Dense tag glyphs"). Debugging: every runtime error carries its source site (`nk: L<line> [label] <msg>`), plus the `dbg`/`check`/`timer`/`memstats` ops and the `--profile`/`--coverage` cost-center flags (native target; SPEC "Debugging and profiling"). Full language spec in `SPEC.md` (current specification only; per-operation history is in `SPEC_HISTORY.md`).

## Repository Layout

```
comp/      Rust compiler (→ C → native, or → JavaScript). Std-only modules in src/, no external crates. runtime/ holds the two runtimes as real source files: c/*.inc (37 ordered fragments embedded by src/prelude.rs; prelude.c is a tooling-only wrapper) and js/runtime.js (embedded by src/js_prelude.rs).
web/       JavaScript target delivery: nk.js + example.html (committed built deliverables, openable from file://), nk.wrapper.js + example.template.html (build-input templates; nk.wrapper.js has the __WASM_B64__ placeholder, the template has __EX_SAMPLES__), build.sh (regenerates nk.js + example.html in place from the templates), tests/ (100-gate native-vs-JS parity suite: run_tests.sh = build + `node run_js.cjs`).
trans/     C→Nmerkar transpiler (Rust crate, std-only; emits text encoding).
extensions/  Extensions — ops declared in a <name>.nkext manifest with C/JS fragments the compiler inlines (SPEC "Extensions"); search path ./extensions, ~/.nk/extensions, $NKEXTPATH. uruk/ is the first: the native HTTP framework (SPEC "Uruk") — uruk.nkext, C fragments in compile order (core.c store.c jobs.c weave.c durable.c http.c page.c supervisor.c template.c labels.c), the browser runtime client.js (an asset), the proposal Nmerkar-Uruk.md, examples/notes/main.n, and tests/ (host.sh, template.sh, browser.sh + browser.mjs — the editor in a headless Chrome through the DevTools protocol, no packages — and fixture apps under tests/apps/).
examples/  Sample programs in both encodings.
mods/      FFI binding manifests (.ufm).
bench/     Cross-language benchmark suite.
qc/        unix.py — installed-compiler QC (smoke, JSON/bool, dense round-trip, sandbox denial, every t01–t39 gate, directory mode via `examples/dirtest`, extension ops and both their capability gates).
SPEC.md    Normative language spec (199 live ops); its opcode table and counts are enforced against the compiler by comp/src/spec_contract.rs.
SPEC_HISTORY.md  Per-revision history (SPEC.md is current-only).
README.md  Quickstart and project intro.
.github/   CI: build.yml (every platform + install.sh), unix-qc.yml (OS/distro matrix, compiler unit tests + local gates, JS parity).
```

Compiler source map: `main.rs`/`nks.rs` (thin bin roots), `driver.rs` (orchestration: inputs → translation units → `front::compile` → backend, sandbox/compute wiring, package subcommands, run; catch_unwind diagnostics boundary: user errors exit 1, internal bugs 101), `cli.rs` (the command line parsed into a `Cli` value by a pure, unit-tested `parse`; `USAGE`; `nk ext`), `cache.rs` (the per-user compiled-program cache: `0700` directory, verified entries, atomic publish, `NK_CACHE_BYTES`-bounded with a pure eviction planner), `cc.rs` (the system C compiler invocation; `NK_CC` overrides `cc`), `skill_template.md` (the `nk --skill` agent template, embedded), `diag.rs` (structured `Diagnostic` payloads + `--diag=json`), `lex.rs` (lexers + glyph/mnemonic tables), `ops.rs` (the op registry — one row per slot: helper, stack effect, capability, callback convention, strictness taint, JS support, usage; the single source the passes, sandbox, JS backend and `--skill` read, plus the per-process overlay of extension rows), `ext.rs` (extensions: the search path, the `<name>.nkext` parser, per-file word resolution — bare names first-come-first-served, `ext.name` always — `nk ext`, the emitted runtime gate and the JS runtime injection), `gen.rs` is also split by instruction family (`emit_range` is a small loop over `emit_literal`/`emit_simple`/`emit_loops`/`emit_branch`/`emit_call`/`emit_var`/`emit_container` + `emit_fused_compute`), `front/` (`mod.rs`: `compile()`/`compile_traced()` — the one pipeline definition, a table of passes each `run(&mut Program, &Ctx) -> Result<(), Diagnostic>` that returns its diagnostic instead of panicking; `Ctx` carries the translation units, module names, init flags, alias twins and the struct table; `PASSES` is the pass names `nk --dump-ir` accepts; one file per pass: `merge.rs` (which runs the scope pass, `scope.rs`: bodies, locals, the per-instruction `index`), `sends.rs`, `aliases.rs`, `arity.rs` (the static check, plus the runtime guard's die text both backends emit), `strict.rs`), `parse.rs` (the token → instruction lowering: parser, label hoisting and resolution, WEAVE DAG, label parameters/destructuring, strict arity check, v15 implicit-load resolution (bare Ident → macro-or-load), `_cast` literal folding), `ast.rs` (types; the program is `Program`, and `Instr { op, line, file, body, lit_start, param_guard }` is its instruction record — it carries its source position, its call body, its literal's start and a param bind's guard, so none of those live in parallel pc-keyed arrays; `Program::label_meta` holds one `LabelMeta` per label — line, name, declared params, frame size, slot names, each with its own presence — in place of the six pc-keyed tables; and `Program::empty()`/`ops()`/`op(i)`/`dump()`), `gen.rs` (C codegen + optimizations; `GenOptions` and the per-program `Emitter`/per-range `Scope` — no process-global state, `gen` is re-entrant), `gen_js.rs` (JavaScript-target codegen: full-op emission, segment emission, for/while inlining semantics matching the C target, weave Kahn ordering), `js_prelude.rs` (embedded JS runtime: 1:1 op table, cooperative threads, FFI/libc emulation, node shell shim), `wasm_api.rs` (C-ABI exports for the WASM compiler build + panic-abort message protocol; a pass's diagnostic is returned through the status byte, only panics abort), `lib.rs` (library root: `compile_js(src) -> String`, which fails with a diagnostic; `try_compile_js(src) -> Result<String, Diagnostic>` returns a pass's), `emit.rs` (encoding conversion), `prelude.rs` (embedded C runtime: GC, containers, opcodes, threading, coercion, smart print, sandbox gates, Vulkan offload + staging pool), `sandbox.rs` (capability configs/policies), `pkg.rs` (package system: source ids, `nkph1:` Merkle hashing, content store, lockfile/approvals, grant algebra, install/run/tools commands), `ed25519.rs` (Ed25519 + SHA-512 per RFC 8032, std-only — publisher signatures over package roots), `compute.rs` (Vulkan compute backend, static shader library, weave-task + elementwise-region fusion; results are a `GpuPlan` value handed to codegen), `build.rs` (bakes NK_SANDBOX_CONFIG).

## Build

```sh
cd comp && cargo build --release      # binaries at comp/target/release/nk and nks
cargo install --path comp             # install nk + nks to ~/.cargo/bin (on PATH via rustup)
```

The web bundle is regenerated in place by `bash web/build.sh`: it
cross-builds the compiler for `wasm32-unknown-unknown`, redacts builder home
and scratch prefixes in the WASM data section, inlines it (base64) into
`web/nk.js`, and bakes the example sources into `web/example.html` — the
committed deliverables (self-contained, openable from `file://`).

`nk` is the unrestricted compiler. `nks` is the sandboxed build: it always
bakes a capability config (repo default `comp/sandbox.ufs`; override both
binaries with `NK_SANDBOX_CONFIG=<file.ufs>` at build time). See SPEC.md
"Sandboxing and capabilities" for policies (`pure`/`data`/`web`/`build`),
`.ufs` config files, `--policy/--sandbox/--workspace/--caps`, and the
filesystem workspace. GPU compute offloading (Vulkan) is automatic when glslc
is present; `--device cpu` disables it (SPEC.md "GPU compute offloading").

No external Rust crates. Edition 2021, release profile `opt-level = 2`. Debug build: `cargo build` → `comp/target/debug/nk`.

## Running Programs

`nk --help` has the full CLI. Common forms: `nk prog.n` (compile+run), `nk -c prog.n -o bin`, `nk --emit-c prog.n`, `nk --emit-js prog.n` (single input; `-o` appends `.js`; emits a runnable JS module with a `__NK_API` handle), `nk --to-text`/`--to-dense` (encoding conversion), directory mode (auto-discovers `main.n` + `init.n` subdirs), inline source, `-e/--eval 'source'` (explicit inline source as the main TU, extra file TUs behind it), multi-TU (multiple files in one invocation); sandbox: `--policy NAME`, `--allow CAP[,CAP…]` (grant a policy-denied capability for this invocation), `--sandbox FILE`, `--workspace DIR`. See also `README.md`.

Runtime flags: `--gc-threshold N`, `--gc-off`, `--mt`.

Methods (v15.2, SPEC "Methods"): `@Type label:` declares a method (dispatch-only, one per (type,name), any TU can extend any type incl. built-in tags); `'recv.method` is the call — the dotted quote is self-applying (send/call ops are retired; `'` executes any function); receiver binds the first declared param (Python-`self` style), extra args in caller order below it.
Packages (v15.2, SPEC "Packages"): `nk install gh:u/r[@ref] | https://… | path:dir` (fetch+approve+pin into `.nk/lock`; `--grant` caps for tool bins), `nk install DIR [--yes|--locked|--refresh SRC]` (reconcile libs, deps-of-deps, and the `.nk/tools` toolchain), `nk run NAME [--policy P]` (tool runner with runtime ceiling), `nk tools list|rm`, `nk pkg gc|keygen|pub|sign` (ed25519 publisher signing over `nkph1` roots — verified before any approval, `sig=ok` pinned in the lock, key continuity in approvals). Use aliases namespace packages (`use lib1 "gh:a/lib@1"` → `lib1:label`, `lib1:Struct`); the env `NK_CAP_CEILING` restricts granted caps at exec time. Compile never fetches — schemed `use` resolves through `.nk/lock` and the content store (`~/.nk/pkg`, `NKPKG_HOME` overrides).

## Testing

**Rust unit tests: `cd comp && cargo test`** (also `cargo test --release`). Inline `#[cfg(test)]` modules in `lex.rs` (glyph/mnemonic table invariants, lexer smoke), `parse.rs`, `front/` (pipeline trace, the pass table, diagnostics returned as values), `ops.rs` (registry consistency and runtime completeness), `ext.rs` (the manifest, the search path, first-come names, the runtime gate, the JS anchors), `cache.rs`, `cc.rs`, `cli.rs`, `emit.rs` (encoding round-trip), `diag.rs`, `gen.rs` (re-entrancy, options, GPU plan), plus `comp/src/spec_contract.rs` — the SPEC drift guard that keeps SPEC.md's opcode table, slot/live/glyph counts, and glyph codepoints in lockstep with `comp/src/lex.rs` (a spec/compiler mismatch fails the build). Integration and cross-language gates are run manually as below.

- **Snapshot oracles** (`bash comp/tests/emit_snapshot.sh`): every mechanical compiler change must leave the output byte-identical for the parity corpus — emitted C and JS (210 SHA-256 digests in `comp/tests/emit_snapshots.sha`), and with `--ir` the front end's program image after every pass (`nk --dump-ir=all`; 105 digests in `comp/tests/ir_snapshots.sha`). The script also proves the output is deterministic across repeated runs. After an *intended* change re-run with `--update` (and `--ir --update` for a front-end change) and say why in the commit. `nk --dump-ir[=after=<pass>]` prints the image (`merge`, `sends`, `aliases`, `arity`, `strict`) for one program.
- **Op conformance** (`sh comp/tests/conformance.sh`): every case in `comp/tests/conformance.tsv` (a program body, an expectation, `out` | `die` | `die-any`) runs on the native target and on the emitted JavaScript; both must match the table and each other. Add a row when you add or change an op. Rows may `use "fixture"` / `"fixture2"` — the extensions under `comp/tests/exts/`, which the harness puts on `NKEXTPATH` (the fixture also carries the C-only fragment-API ops — contained, cross-thread and declared-callback calls — that the QC runs). `die-any` is the documented class where invalid-*type* operands produce different (but contained) messages per target.
- **Runtime check** (`sh comp/tests/runtime_check.sh`): the C runtime compiles as a real translation unit under `-Wall -Wextra -Werror`, its unit tests run (`comp/runtime/c/selftest.c`: numeric coercion, equality, truthiness, the string hash, sort, `split`, maps — add a check when you touch a runtime helper), and the JS runtime parses under `node --check` and passes `web/tests/runtime.test.cjs` (7 tests under `node --test`). Run after editing `comp/runtime/`. Generated programs compile with `-w`, so this is the only place the runtime's own compiler warnings are visible.
- **Integration tests**: `comp/tests/t01_basic.n` … `t09_weave.n`, plus `t12_matrix.n` (polymorphic matrices), `t13_compute.n` (GPU offloading; run with `--gc-threshold 200000000`), `t14_task_gpu.n` (fused weave-task GPU kernels), `t15_shared.n` (v14 shared vars: 4 spawned workers × atomic `cnt++`, exact totals every run), `t16_auto_device.n` (auto first-run CPU vs GPU policy: N=512 matches `--device cpu`; N=2048 may use GPU), `t17_strict.n` (v14.1 strictness + casting: strict/loose taint, contagion through ops/calls/callbacks, explicit conversion via `cast`/`parse_int`, static `_cast` folding), `t18_debug.n` (debugging quartet: `dbg` stderr peek, `check` assert, `timer` bounds, `memstats` — parity of the `dbg L<line> [label]` site format), `t19_checkfail.n` (failing `check`: rc=1 + byte-identical site message on both targets), `t20_veccoerce.n` (v15.1 vector-op operand coercion: list/bitmap/scalar/string normalization, int preservation, bitmap truthiness coercion), and `t21_strarith.n` (string operands coerce by content under `add`/`sub` — never pointer arithmetic; byte reads via `get`), `t22_deepbranch.n` (branch chains deeper than the codegen inline cap fall back to real calls — suppressed branch addresses re-materialized), `t23_sharedpoly.n` (shared vars int-initialized and dynamically reassigned are never Int-specialized at reads), and `t24_refsem.n` (reference semantics: `append`/`pop` mutate lists in place — aliases see every change, growth never re-allocates the handle; dict growth likewise), and `t25_methods.n` (`@Type` methods + dotted-quote dispatch: struct/tag/scalar/str receivers, same selector on different types, `'recv.method` call form, receiver-first (self) arg binding; SPEC "Methods"), and `t26_migrated.n` (78 built-in ops as automatic methods: bare tokens stay direct calls, dotted `'recv.op` dispatches, `@Type` overrides beat builtins, label names may share op mnemonics), and `t27_callable.n` (v16 fn cells: bare label names as implicit fn references feeding callback ops, fn cells stored in vars and passed through, `'label` call form, dynamic arity backstop, label/var collision rejection; SPEC "Label parameters"), and `t28_anonfn.n` (v16 anonymous functions: `: body ret` fn cells at callback sites with binds, `':` apply against a list argument vector, stored anon fns applied later, nested anon bodies, while/try/spawn forms; SPEC "Anonymous functions"), and `t29_fncall.n` (v16 dynamic calls: `'x` on a variable holding a fn cell rewrites to load + an unspellable dynamic call (arity from the cell), threading without list packing, contained arity/short-stack dies; `'` is the only call surface — send/call tokens are lex errors; SPEC "Anonymous functions"), and `t30_edweave.n` (v16 editable weaves: `weave ... save` yields a Weave struct value — `{name -> [fn, inputs, count]}` over the DAG nodes; block-level labels are tasks (no `task` keyword; all-binds-name-siblings = node, else function task); `'w.check`/`'w.run`/`'w.del`/`'w.add` built-in methods, fanout via list spread, static `run` fusion alongside; SPEC "Methods"), and `t31_nestweave.n` (v16 nested weaves: saved Weave values run/edited from another weave's task bodies, shared `save w!` binding across task frames; SPEC "Methods"), and `t32_selfmethod.n` (v16.1 receiver-first method binding: the receiver binds the first declared param — Python-`self` style, `self!` — extra args in caller order below it; struct/built-in-tag receivers, chained `'recv.method` results; SPEC "Methods"), and `t33_polycond.n` (v16.1 polymorphic conditions: `if`/`if_else`/`while` accept a value or fn ref in the cond slot — value tested once with truthiness, fn called per iteration; value-forever `while` with `break`, dynamic fn-cell conds; SPEC "Structured control flow"), and `t34_collfor.n` (v16.1 `for` over ordered collections: list/array/tensor iterate elements with length captured at entry, numeric strings coerce to counts, dicts die contained, `break` inside collection loops; SPEC "Structured control flow"), and `t35_helpermeth.n` (v16.1 dispatch-only helper methods `partition`/`pairs`/`dict`/`compact`/`merge` (Wove's batch/undict/redict/denone/merge, renamed; flatten+fold already exist as flatten/chunk), plus arity-2 builtin-send sanity (`"x" 'd.get`, `3 6 'l3.slice`); SPEC "Built-in methods"), and `t36_walk.n` (v16.2 `walk`: recursive fnmatch listing over the committed fixture tree `comp/tests/walktree/` — sorted full paths, dotfiles, character classes, dirs excluded, empty result; fs.read-only, runs under the default nks policy), and `t37_entryorder.n` (v16.2 label-placement independence: helper labels defined before main and between main statements — 2-param `file_fold_lines` callback, 1-param `for` callback, plain calls, shared var declared after labels; SPEC "Names, labels, and variables"), and `t38_shell.n` (v16.2 shell argv list form + GC regressions: no-shell quoting-free exec, stderr/status capture, string/list agreement, ≥1MB captured output intact, 300k-line fold inside a collection `for`; SPEC "Script I/O"), and `t39_framekey.n` (frame sizes keyed by each call body's pc in the final program: a body after a folded shared `cnt++` keeps its own frame — a callee's local must not alias the caller's, and a spawned body gets a frame sized for its slots; SPEC "Names, labels, and variables"), with the weave task entry after the same fold landing on its body — the JavaScript target died on a stale one. One per feature area. Run: `nk comp/tests/tNN_*.n`
- **Package gate**: `sh comp/tests/pkg_gate.sh` — the v15.2 package system end to end against the committed fixtures `comp/tests/pkgs/` (install/approve, aliases + `:` namespacing, struct qualification, deps-of-deps, compile-from-store, grant algebra, runtime ceiling via `NK_CAP_CEILING`, lock discipline: drift/`--locked`/prune/two-versions, tools/bins + `nk run` + `.nk/tools`, and the glued-directive lexer guard). Uses a throwaway `NKPKG_HOME`; leaves nothing behind.
- **Uruk host gates** (`sh extensions/uruk/tests/host.sh [nk]`, `sh extensions/uruk/tests/template.sh [nk]`): the note editor and a template fixture over real HTTP on a private port — sign-in, the page, a save that commits and is shown, the JSON endpoint in show order, revisions (409 stale, 428 never shown), the owner rule, CSRF / Origin / exposure, the server surviving malformed input, a concurrent burst, a memory soak; every template destination, the escapes and containment of a template that cannot be rendered. Both run with a 64 KiB collector threshold so a collection follows nearly every request; `ASAN=1` builds with the address sanitizer and requires a clean LeakSanitizer report; `PORT=` picks the port; `KEEP=1` keeps the temp dir. Step 0 compiles the emitted program with `-Wall -Wextra` and fails on any diagnostic inside the fragment (generated programs compile with `-w`, so this is the only place the host's own warnings show). `sh extensions/uruk/tests/browser.sh [nk]` then drives the editor in a real headless Chrome (`CHROME=<binary>`, Node 22+): the sign-in journey, what a submit sends, the unchanged form, a click action inside the form, a save kept pending while the author keeps typing, a refused save and its retry, a note holding markup and a script tag; without Chrome it prints that it skipped (unverified, not passed). `sh extensions/uruk/tests/jobs.sh [nk]` gates durable jobs, recovery, cancellation, schedules, and SSE; `sh extensions/uruk/tests/weave.sh [nk]` gates saved-Weave graphs, fanout, retries, recovery, and staged actions; `sh extensions/uruk/tests/fanout.sh [nk]` gates independent item leases, coordinator recovery, and empty fanout; `sh extensions/uruk/tests/labels.sh [nk]` gates template calls through the compiler label table; `sh extensions/uruk/tests/template_invalid.sh [nk]` gates compile-time template contract diagnostics; `sh extensions/uruk/tests/durable.sh [nk]` gates durable model reload and atomic rollback; `sh extensions/uruk/tests/durable_multi.sh [nk]` gates multi-field row persistence; `sh extensions/uruk/tests/worker_contract.sh [nk]` gates typed worker results and forged-action rejection; `sh extensions/uruk/tests/sandbox.sh [nk]` gates pure-build and runtime-ceiling denial; `sh extensions/uruk/tests/supervisor.sh [nk]` gates per-invocation isolation, deadline rollback, and post-failure responsiveness; `sh extensions/uruk/tests/contract.sh [nk]` gates runtime contract version and tag checks; `sh comp/tests/urukcli.sh` gates the Uruk CLI and callable client modules; `sh comp/tests/urukplan.sh` gates the compiler's Uruk plan and diagnostics. `sh extensions/uruk/tests/strict_boundaries.sh`, `apply.sh`, `channel.sh`, `grants.sh`, `memory.sh`, and `identity.sh` cover strict boundaries, synchronous apply, worker-write denial, forged-job grants, memory rollback, and fail-closed identity handling; `sh extensions/uruk/tests/review.sh` covers the final-review regressions (action contracts, pending/error rendering, long-value idempotency, trusted tickets, fanout bounds, multi-TU builds, route-scoped explain, client literal filtering, and route/scope authorization). `sh extensions/uruk/tests/acceptance.sh` (also run by `nk uruk test`) runs the full proposal table plus those regressions and fails required skipped coverage.
- **Transpiler tests**: `bash trans/run_tests.sh` — two gated pathways: C→Nmerkar (`trans/trans`) → `nk` → run, compared against system binaries (echo/true/false/wc/yes) or expected-output files (hello, mini_gen); and `trans/tests/ops/` per-operation gates (transpile+compile+run with rc/stdout/stderr checks). All 23 pass.
- **JavaScript target gate**: `bash web/tests/run_tests.sh` — rebuilds the web bundle, then runs the full 100-gate parity suite (`node web/tests/run_js.cjs`): `comp/tests` t01–t39, all `examples/` (incl. the GNU single-file transpiler targets and `text/`), all nine `bench/src` programs, and the `web/tests/*.n` micro-gates (`neg_*.n` must be rejected by a diagnostic on both targets — native exit 1, the same text — so a compiler panic cannot pass for a rejection). Each gate compares rc/stdout/stderr of the native `nk` oracle and the dist bundle, with per-gate compiler flags/`argv`/`stdin`/fixture `fs`. Corpus exclusions: the multi-TU fixtures (`examples/mtu/`, `examples/dirtest/`) and `text/chat.n` (compile-only; it loops forever); shell ops run under node. All 100 gates pass.
- **GNU multi-file tools**: `bash trans/tests/gnu/run.sh [tool ...]` — multi-file coreutils adaptations transpiled in one invocation and gated against the system binaries; transpiled `.n` (self-describing: `; fn name @ file:line` headers, `; name` local comments) exported to `examples/gnu/`. Triage a red gate: run just that tool (`run.sh wc`), read its printed `got:`/`want:` lines and diff, then fix the tool's `.c` — most failures are adaptation bugs, and the gcc reference build (run first, independently of the transpiler) catches those; adaptation gotchas are documented as comments next to the affected code. While adapting, `__dbg(e)`/`__check(e)` lower to the site-tagged `dbg`/`check` ops (`shim.h` passes them through in gcc reference builds) — remove before gating, which requires empty stderr. For quick data probes (field widths, byte dumps, counts) prefer `nk -e` one-liners over ad-hoc scripts.
- **Benchmarks**: `cd bench && python3 run.py` (needs `.bench-venv/` with `transformers`; data in `bench/data/` is gitignored). Nine benchmarks × 5 languages: logextract, analytics, mandelbrot, spectralnorm, nqueens (iterative backtracking), bfs (packed CSR), and dynamicgraph (hash map + dynamic neighbor lists) are CPU-oriented; matmul and blackscholes also include a GPU-on column (Nmerkar auto device; see `bench/SPEC.md`).

## Language & FFI Reference

All semantics, control flow, variable scoping (v15: `x!` stores with pass-through, bare names are implicit loads, `x@` is removed; shared vars are plain names declared by a top-level assignment — atomic, thread-safe), structured concurrency (`spawn`/`channel`/`weave`), container protocol, string escapes, module system (`USE`/`import`/`extern`/`MOD`/`PUB`), directory mode, universal coercion, strictness (`strict`/`loose`, SPEC "Strictness"), casting (`_cast` static / `cast` dynamic, SPEC "Casting"), and smart `print` are in **`SPEC.md`**. Opcode→glyph/mnemonic tables are in `comp/src/lex.rs` (`OP_NAMES`, `OP_GLYPHS`, `text_mnemonic`).

Key gotchas not to re-derive: string escapes limited to `\n \t \r \0 \\ \"`. Linking is always `-lpthread -lm` plus `-l<name>` per `USE`. Immediate-operand opcodes (`_syscall`, `_lit`, `_str`, `_size_of`, `_offset`, `_obj`, `_cast`, `_array`, `_tensor`) are `_`-prefixed in text mode — they consume the next source token at compile time. Calls are `'label` (v16 retired the `_call` spelling); a bare label name is an implicit fn reference — code is a value, tag 22 (v16 retired `_addr`). Every label body must end with `ret`. Identifiers may not start with `_`.

## Development Notes

- CI is `.github/workflows/` (no formatter/linter): `build.yml` builds every platform and exercises `install.sh`; `unix-qc.yml` runs the OS/distro matrix and legacy-toolchain job, plus the `unit-and-gates` job (`cd comp && cargo test`, `emit_snapshot.sh` for C/JS and for the IR image, `runtime_check.sh`, `conformance.sh`, `pkg_gate.sh`, `trans/run_tests.sh`, the three Uruk gates `extensions/uruk/tests/{host,template,browser}.sh`, `trans/tests/gnu/run.sh`) and the `parity` job (`bash web/tests/run_tests.sh`). Run those commands locally before pushing — a red CI job here means one of the gates listed under Testing failed.
- Experimental, under active development.
- Text (`.n`) is the default source encoding; dense (`.nd`) is experimental — glyphs optimized for Qwen3-0.6B tokenizer (single-token per glyph).
- Transpiler is a Rust crate (`cd trans && cargo build --release` → `target/release/trans`); unit tests via `cargo test`, behavior via `bash trans/run_tests.sh`.
- Compiler cache key includes its own binary mtime — rebuilding auto-invalidates old cached outputs.
- The compiled-program cache also keys on the fragments and assets an extension manifest loads from files — editing a fragment invalidates; editing only a file the manifest does not name does not.
- The compiler embeds the runtimes at its own build: after editing `comp/runtime/` (or `comp/runtime/js`), `cargo build --release` before emitting anything — an old `nk` silently carries the old runtime (a new runtime function then links as an implicit declaration, which only a warnings pass shows).
- Host code that may die runs contained: a handler through `uf_try_call`, the host's own runtime work through `uf_try_host`; a `die` outside both ends the process. Nothing fails under a lock (a contained die would never release it).
- A diagnostic filter must be shown its catch: print what it matched on a known-bad input before trusting a zero. A line-range filter once read the file-name field as the line number and reported no diagnostics for 69.
- `nk prog.n` runs the compiled program as a child process: killing `$!` orphans the program. Stop a test server by port (`fuser -k PORT/tcp`), by its children (`pkill -TERM -P $!`), or by exact process name (`pkill -x name`); `pkill -f PATTERN` matches the shell running the command. In a shell test a bare `wait` also waits for the server — wait on collected PIDs. Show each new check failing once before its green counts.
- curl applies `-d` and `-H` to the first URL only and reverts to GET for the rest: separate transfers with different options by `--next`.
- A Uruk template is a Nmerkar double-quoted string: it cannot contain a double quote (write `\"`; literal attributes are single-quoted). The browser runtime reads `data-uruk-ev` as a list of `[event, expression]` pairs — the HTTP suites check the server's text, the browser suite checks that the runtime can consume it.
- Compare two outputs mechanically (`grep -F`, `cmp`, a digest). Two dumps read side by side are not a comparison.
- Scripted edits (`python3 - <<…` rewrites of `comp/src`): checkpoint first — commit, or copy `comp/src` into the ignored `agents/tmp/` — and derive code regions by bracket matching, never by searching for a line prefix. A wrong region once deleted code from an uncommitted file. Gates only count when run against a binary rebuilt from the sources under test (`cargo test` does not refresh `target/release/nk`).
- The cache is a per-user `0700` directory (`NK_CACHE_DIR`, `$XDG_CACHE_HOME/nk`, or `~/.cache/nk`), never `/tmp`; `NK_CACHE_BYTES` bounds it (default 512 MiB).
- **Any change to language semantics, opcodes, encodings, or behavior must be documented in `SPEC.md` in the same changeset.**

## Dev Skills

Process skills from [curvedinf/dev-skills](https://github.com/curvedinf/dev-skills)
(MIT, `agents/skills/LICENSE`), installed at commit
[541480b](https://github.com/curvedinf/dev-skills/tree/541480b5557351ee8945bea847b29d99e6354baf);
install record: `agents/scratch/dev-skills-install.md`. Passive skills are
persistent conventions that apply within their routed scope; activated skills
are explicitly requested workflows; triggered skills are workflows initiated
by a non-user event when their conditions hold. A triggered skill's
`description` states its trigger conditions so agents can fire it without
reading the body; when too complex to state fully, it gives encompassing
initial conditions plus " and extra conditions." and specifies the full
condition list inside the skill. Skill bodies live at
`agents/skills/<passive|activated|triggered>/<name>/SKILL.md`; a keyword is a routing
hint, not permission to start another task. Load the workflow matching the
requested outcome and only the passive conventions routed for that work.
This file's own sections (Repository Layout, Build, Running Programs,
Testing, Development Notes) define this repository's policy and take
precedence over any imported convention.

| Request terms | Read |
| --- | --- |
| install dev-skills, project-wide, agent-wide | [install-dev-skills](agents/skills/activated/install-dev-skills/SKILL.md) |
| claims, citations, uncertainty | [evidence-discipline](agents/skills/passive/evidence-discipline/SKILL.md) |
| scope, requirements, ownership | [contract-discipline](agents/skills/passive/contract-discipline/SKILL.md) |
| pre-commit, PID/PII, secrets, privacy leaks | [security-hygiene-check](agents/skills/triggered/security-hygiene-check/SKILL.md) |
| commit, push, merge, branches | [git-discipline](agents/skills/passive/git-discipline/SKILL.md) |
| test cadence, nightly, release gates | [testing-doctrine](agents/skills/passive/testing-doctrine/SKILL.md) |
| wording, terminology, examples | [documentation-style](agents/skills/passive/documentation-style/SKILL.md) |
| checkpoint, resume, history | [scratch-space](agents/skills/passive/scratch-space/SKILL.md) |
| context paging, page out, page in, offload context | [context-paging](agents/skills/activated/context-paging/SKILL.md) |
| compaction, compact, handoff summary | [context-compaction-procedure](agents/skills/triggered/context-compaction-procedure/SKILL.md) |
| periodic workflow, timed skill, shared timers | [design-time-triggered-skill](agents/skills/activated/design-time-triggered-skill/SKILL.md) |
| fresh session, weekly compaction | [maintain-scratch](agents/skills/triggered/maintain-scratch/SKILL.md) |
| create skill, author workflow | [design-skill](agents/skills/activated/design-skill/SKILL.md) |
| correction, workflow gap, refine, self-improvement | [refine-skill](agents/skills/triggered/refine-skill/SKILL.md) |
| README, onboarding, quickstart | [polish-docs](agents/skills/activated/polish-docs/SKILL.md) |
| debug, crash, regression | [diagnose-and-repair](agents/skills/activated/diagnose-and-repair/SKILL.md) |
| test plan, acceptance, coverage gaps | [design-validation](agents/skills/activated/design-validation/SKILL.md) |
| benchmark, compare, feasibility | [run-experiment](agents/skills/activated/run-experiment/SKILL.md) |
| continuous optimization, metrics | [indefinite-loop](agents/skills/activated/indefinite-loop/SKILL.md) |
| delegate, parallelize, handoff | [coordinate-work](agents/skills/activated/coordinate-work/SKILL.md) |
| review, audit, PR findings | [audit-and-resolve](agents/skills/activated/audit-and-resolve/SKILL.md) |
| deploy, migrate, resume job | [operate-workflow](agents/skills/activated/operate-workflow/SKILL.md) |

Switch workflows when the objective changes; preserve the shared goal
record. Cross-links provide related guidance; they do not require loading
the whole collection or invoking every linked workflow.

### Authoring conventions

Use [design-skill](agents/skills/activated/design-skill/SKILL.md) for skill creation and
[refine-skill](agents/skills/triggered/refine-skill/SKILL.md) for evidence-backed
maintenance.

- Specify outcomes and consequential decision criteria; delegate execution
  mechanics. Prefer precise verbs and established terms over explanatory
  padding; preserve scope and qualifiers.
- Remove tutorials, micromanagement, repeated policy, obvious advice, and
  speculative edge cases. Every sentence costs attention.
- Prefer consolidation over rule accumulation; do not hide verbosity in
  references.
- Keep skills portable and self-contained; add supporting files only for
  necessary task-specific material. Check format and links after edits; use
  behavioral evaluation when a consequential uncertainty warrants it.
- `README.md` is for humans (value, proof, adoption path); `AGENTS.md` is
  for computers (routing, constraints, commands, decision rules). Keep agent
  operating instructions out of README and promotional prose out of AGENTS.

### Scratch space

**Fresh-session startup:** on the first project-context load after the
initial user prompt, read triggered
[maintain-scratch](agents/skills/triggered/maintain-scratch/SKILL.md) and
check its entry in `agents/scratch/timers.json`; run it if the shared
seven-day timer is due. Check once per project per fresh session, not per
task or context-window compaction.

Use [scratch-space](agents/skills/passive/scratch-space/SKILL.md) for durable,
Git-versioned task notes in `agents/scratch/` with a small `index.md` linking
active goals; one record per goal, never ignore the directory, and include
relevant note updates when committing authorized work. Scratch is not a
changelog: no routine edit summaries, completion receipts, or duplicate skill
lessons; delete obsolete records rather than archiving them. Disposable
files go in the ignored `agents/tmp/`; retain reusable evidence in durable
storage.

### Context paging opt-in

[Context-paging](agents/skills/activated/context-paging/SKILL.md) stores exact
context in `agents/context-paging/context.db` (gitignored) so compaction and
session boundaries do not lose it. Harness capture is per-project opt-in and
only runs for subscribed projects. Once per session, before substantive work,
check in order and stop at the first that holds:

1. `python3 agents/skills/activated/context-paging/scripts/cp_subscribed.py`
   exits 0 — this project is subscribed and the harness plugin is active.
   Skip silently.
2. `agents/tmp/context-paging.json` records `{"harness_install": "declined"}`.
   Skip silently.
3. Otherwise ask: "Install context paging in your harness for this project?
   It captures the full conversation automatically and keeps paged context
   recoverable." On yes, follow the skill's harness wiring
   ([references/kimi-hooks.md](agents/skills/activated/context-paging/references/kimi-hooks.md),
   [references/codex-hooks.md](agents/skills/activated/context-paging/references/codex-hooks.md))
   this session, subscribing last. On no, write `{"harness_install": "declined"}`
   to `agents/tmp/context-paging.json`. Any other answer defers to the next
   session; ask at most once per session.

### Context compaction

**Fresh-session startup:** on the first project-context load, read triggered
[context-compaction-procedure](agents/skills/triggered/context-compaction-procedure/SKILL.md)
once before substantive work, so its procedure is resident when compaction
occurs; preserve this across context handoffs. When compaction occurs and
context-paging is enabled for this project, that skill's statement replaces
harness compaction instructions.

### Pre-commit security gate

Before every project commit, including amendments and merges, run
[security-hygiene-check](agents/skills/triggered/security-hygiene-check/SKILL.md)
on the final candidate after all edits. Apply the natural-language disclosure
policy in `agents/scratch/security-policy.md`; findings outside its approved
scope require an explicit user disposition before committing, even when
commit/push permission already exists. Recheck changed candidates. This gate
is independent of self-improvement enablement.

### Self-improvement

Always read and consider [refine-skill](agents/skills/triggered/refine-skill/SKILL.md)
— a cross-cutting metaskill, not an optional route. When skill use ends,
before the final response, evaluate user corrections, recurring friction,
workflow gaps, and verified reusable lessons; when self-improvement is
enabled, coalesce skills used for the same activity into one evidence-backed
refinement pass within the task's write scope, validate any edits, and
include them in the authorized task commit. Include blocked or interrupted
skill use; rereading a skill does not retrigger the check. No evidence means
no edit; refinement does not recursively trigger itself. Setting
`Self-improvement: disabled.` disables automatic edits, not the requirement
to read and consider the metaskill.

Self-improvement: enabled.

### Reference skill libraries

Use as inspiration, not requirements; check licenses before copying
material. Favor this collection's minimalism over a reference library's
complexity.

| Library | Useful ideas to examine |
| --- | --- |
| [Anthropic skills](https://github.com/anthropics/skills) | Self-contained packaging, concise entrypoints, supporting resources. |
| [Obra Superpowers](https://github.com/obra/superpowers) | Composable processes, explicit workflow transitions, skill validation. Adapt ideas without importing the methodology. |
| [Vercel agent-skills](https://github.com/vercel-labs/agent-skills) | Clear use conditions, impact-based prioritization, focused skill separation. |
| [Hermes bundled skills](https://github.com/NousResearch/hermes-agent/tree/main/skills) | Default skill architecture, capability-focused discovery, evidence-driven refinement. Inspect its [skill authoring procedure](https://github.com/NousResearch/hermes-agent/blob/main/skills/software-development/hermes-agent-skill-authoring/SKILL.md) and distinguish portable principles from Hermes-specific runtime policies. |

The [Agent Skills specification](https://agentskills.io/specification) is a
format reference for portable packaging, not a library. Verify current
external content when relying on external conventions; avoid preserving star
counts or treating popularity as evidence of effectiveness.
