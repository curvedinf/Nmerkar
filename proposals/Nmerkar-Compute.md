# Automatic batching and fusion for Nmerkar weaves

Design proposal for Uruk and background work, 28 December 2026

**Use the weave as the execution plan.** Task parameters tell the compiler which results depend on each other. The way a caller uses a result tells the runtime when the work matters. Nmerkar can use those facts to fuse arithmetic, batch independent work and select hardware automatically.

Uruk owns requests, authorization, tickets and recovery. Web requests, scheduled jobs and native programs can share the same compute scheduler. A native weave can use it without starting Uruk or opening a database.

[Application code and CLI arguments](#where-settings-belong) define the inputs to this plan. The [repository audit](#environment-audit-and-migration) lists each environment dependency and its replacement.

## One weave, three uses

This program runs today. It generates 1,024 samples, doubles each one and adds one. The caller waits for the result and prints `2047`.

```nmerkar
use "uruk"

weave
  samples:
    ret 0 input range float tensor
  scaled: samples!
    ret samples 2.0 mul
  scored: scaled!
    ret scaled 1.0 add
save evaluate!

1024 evaluate job result 1023 get print
ret
```

The same saved weave works in a request handler or a background job. Only the last expression changes.

| Nmerkar expression | Existing behavior | Proposed scheduling decision |
| --- | --- | --- |
| `1024 evaluate job result` | The caller waits for the final value. | Run its ready dependencies promptly. Include compatible work already waiting. |
| `1024 evaluate job scores! show` | A page can display a pending result and update when it arrives. | Prioritize visible work while the page is subscribed. Let the handler return. |
| `1024 evaluate job consume` | The host keeps the durable job. The caller drops its ticket. | Use available capacity to batch work when nobody is waiting. |

## Derive the contract from the program

`job` makes work durable. `result` establishes a waiting caller. `show` exposes the result to the page. `consume` only discards a value. Keep those meanings intact.

For a direct `job result`, the compiler can tell the scheduler about the wait at submission. A caller can also save a ticket with `1024 evaluate job ticket! consume` and use `ticket result` later. When that happens, promote the unfinished dependencies of the existing job. Another caller dropping a copy of the ticket cannot cancel that demand.

Use the actual wait deadline when one exists. A request can join a batch that is ready to run without waiting for more arrivals. Background work can fill spare capacity. Bound batch sizes and give older work a turn. A caller need only express what it does with the result.

## Where settings belong

**Put application settings in ordinary Nmerkar source. Pass build and test settings as CLI arguments.** Remove environment-based reads, writes, overrides and forwarding. There is no required filename, extra parser or separate settings language.

Use normal values, labels and postfix calls in the source that owns the work. The two calls below are proposed additions. The dictionary syntax is already part of Nmerkar.

```nmerkar
use "uruk"

{"device" "auto" "gc_bytes" 1048576} runtime
{"workers" 2 "attempts" 3 "lease_ms" 30000 "wait_ms" 5000} uruk.host
```

A worker here is a thread that claims one ready durable **step** at a time. Two workers can take spelling and grammar from the same job. They can also take steps from different jobs. This count is independent of HTTP connections, the number of items in a batch and the fanout written on a weave task.

Omit `workers` for automatic sizing under the available CPU and memory budget. Set it to a positive integer when concurrency matters to the application. Keep the ordinary `job` expressions above in either case. A choice of two workers never implies a latency target or a device.

Validate settings at their source locations. The compiler must be able to evaluate device and allocator defaults before code generation. Use the resulting values before the first allocation. Freeze host values before the first `job`, `every` or `serve`. Reject unknown fields, conflicting declarations and late changes. Report effective values and their origins in the plan. Existing programs need no declarations to use automatic placement.

### Build and test commands

Each tool passes arguments directly to its child. These **proposed** invocations select a C compiler, test a single worker and exercise two workers under AddressSanitizer.

```sh
nk --cc /usr/bin/cc --device cpu -c main.n -o app
nk uruk test main.n --port 0 --workers 1 --gc-threshold 65536
sh extensions/uruk/tests/weave.sh --nk comp/target/release/nk --workers 2 --asan
```

A test may explicitly replace a source default for that run. The test runner records the effective arguments and keeps overrides out of release builds. `--` separates tool options from the application's arguments. A tool may narrow the allowed targets and capabilities. A test option cannot widen them. No launcher may translate an argument back into an environment variable.

## How work combines

**Horizontal batching** runs independent instances of the same operation together, even across requests. **Vertical fusion** runs successive operations in one loop or kernel. The compiler finds the longest safe chains. The scheduler can batch a whole chain or just one step.

### A numeric batch

A local test ran `2 × x + 1` over 1,000 fanout items of 1,024 samples each. Each fell below the 65,536-element default in `uf_gpu_task`. With the same samples manually flattened into one array, software Vulkan recorded one task dispatch. The scheduler would form batches automatically, subject to memory and time limits.

### Which operations can fuse

In the example, `scaled: samples!` and `scored: scaled!` declare separate durable steps. Uruk must be able to resume at `scored` after a crash. The scheduler can batch many ready `scaled` steps, commit each independently and then batch the ready `scored` steps.

When the product is only an intermediate value, write the calculation in one task. Replace the two tasks above with this one.

```nmerkar
  scored: samples!
    ret samples 2.0 mul 1.0 add
```

Uruk now records one step after `samples`. The compiler can fuse the two operations into a single loop or kernel and keep each product in a register. The same rule applies across ordinary calls and local task boundaries wherever the compiler proves that intermediate results, errors and effects remain unobservable.

With 1,024,000 samples at eight bytes each, eliminating the intermediate avoids 8,192,000 bytes of storage plus one write and one read per sample. Count those savings separately from launch count. A fused kernel can still write every intermediate.

### A page request and a background queue

In `extensions/uruk/tests/apps/weave/main.n`, the `proofread` weave sends the same text to spelling and grammar, then adds the two counts. For `"aabb aabb"` each check returns four and the ticket returns eight. The source, both checks and the total remain four recoverable steps.

Across documents, collect spelling calls together and grammar calls separately. Let both groups proceed independently. Join counts by ticket even when the groups finish out of order. A worker must explicitly provide a batch entry point with per-item results and errors. Otherwise each `read` stays an individual call.

A page waiting on a spelling result can share a dispatch with ready background documents when their access rules and worker implementations match. The page never waits for the background queue to fill.

## How the compiler and runtime cooperate

### Compile one plan for each graph

Today `analyze_tasks` in `comp/src/compute.rs` sees only static `Ins::Weave` instructions. Feed both static and saved `WeaveMeta` into the same analysis. Remap task references together when instructions move. Use stable task identities and the existing `TExpr` expressions to build a plan independent of hardware.

Infer types, shapes and effects, then check dynamic assumptions at runtime. Start with pure elementwise arithmetic on dense buffers. Group adjacent operations into a region when shapes match, errors retain their source and no intermediate must be published. Stop at shared mutation, unknown calls, external effects and required checkpoints.

Static `run` publishes task values and `'graph.run` returns a results dictionary. Preserve both interfaces. Recheck edited graphs before execution and use the existing executor for unsupported shapes or calls. Emit a C loop for every eligible region and a Vulkan variant when available. Keep `GpuPlan` as the GPU-specific output of this analysis.

### Preserve values across durable steps

**A type change already affects results.** A CPU test divided the final sample of a floating-point tensor by two. The local saved weave returned 511.5 for 1,023 ÷ 2. Uruk’s JSON ledger rebuilt the same tensor as an integer list, yielding 511. Fusing across that conversion would silently change the answer.

Store new internal numeric values as versioned buffers carrying element type, dimensions, layout and bytes. Pin the graph version, encoding and task boundaries at submission. Keep existing jobs on their original decoding path and preserve public JSON. Queues own immutable input buffers so workers can release their execution contexts.

### Dispatch ready work and commit independently

Group ready items that share a computation, type, shape, layout, numerical rules and authorized execution context. Keep each ticket and output offset separate. Dispatch when a caller is waiting, the device is free or the batch reaches a size or memory limit. Reserve enough time to finish before the earliest active deadline or lease expiry.

Uruk’s `jobs.c` and `weave.c` should leave excess work in the ledger. Claim a batch in a short transaction with a separate lease per durable step. Compute outside the lock. Before each commit, check the lease token and cancellation state. Discard stale results, retry only failed steps and release dependents only after success. Uruk fanout keeps one lease and input order. Native static fanout keeps completion order.

## Hardware selection and rollout

### Choose a device for the actual batch

Enforce capability and memory limits. Preserve division errors and rounding, keeping multiply and add separate where necessary. Verify the [SPIR-V environment and enabled features](https://docs.vulkan.org/spec/latest/appendices/spirvenv.html) before dispatch. Local validation flagged SPIR-V 1.5 under Vulkan 1.1. The shaders also required `shaderFloat64` and `shaderInt64`, which the runtime had left disabled. Use the CPU until a compatible variant passes validation.

For each eligible target, estimate **queue delay + setup + packing + transfers + execution + result delivery**. Include cold initialization and reuse data already on the device. Choose the earliest finish for a waiting caller. Otherwise favor the most completed items per second within memory and fairness limits. Use the CPU for unseen sizes until offline calibration or nearby measurements support offload. Update estimates by device, region and size range.

The design draws on [ACRoBat](https://arxiv.org/abs/2305.10611) for compile-time analysis, [DyNet](https://arxiv.org/abs/1705.07860) for batching ready operations and [StarPU](https://starpu.gitlabpages.inria.fr/features.html) for measured costs and data location. Compilation stays off the request path.

### Implementation order

| Stage | Deliverable | Evidence required to proceed |
| --- | --- | --- |
| 1. Remove implicit settings | Move application controls into source and tool controls into CLI arguments. Use the [audit below](#environment-audit-and-migration) as the checklist. | Verify the same plan, permissions and results across clean launches, cached builds, direct runs and test runners. |
| 2. Establish parity | Shared graph analysis, typed durable values and a plan dump showing why fusion stops. | Static, saved and durable cases agree on typed arithmetic. Graph edits, moved labels, errors and restarts preserve their contracts. |
| 3. Optimize on CPU | Batch ready items and fuse pure chains. Keep the original executor available. | Compare the baseline, batching alone, fusion alone and both together. Verify late waits, shared tickets, cancellation, stale leases, partial failure, ordering and recovery. |
| 4. Add device selection | Reuse Vulkan, track resident buffers and measure dispatch costs. | Validate on physical hardware. Force CPU execution, missing features and insufficient memory. Check outputs and count bytes moved and allocations removed. |

### Decision to ship

Replay the same arrivals and mix of page requests and jobs in all four modes, cold and warm. Report p50, p95 and p99 response times, completed jobs per second, queue time and peak host and device memory. Enable the scheduler when it increases throughput within the agreed page latency and memory limits. Physical GPU performance remains unmeasured.

Defer multi-device splitting and [Loom’s MI100 backend](https://github.com/curvedinf/hrx-system/blob/gfx908/docs/mi100-compiler-remaining-work.md) until measurements identify a remaining bottleneck. Both can reuse the same plan and execution contract.

## Environment audit and migration

The 28 December working tree based on `43bbe9e` contains **87 distinct names** referenced directly by environment access, tool launches, shell expansion or build metadata. Each name counts once, even when several callers set it.

| Scope | Distinct names | Migration |
| --- | ---: | --- |
| Uruk, compiler and native runtime controls | 41 | Ten `URUK_*` names, 26 `NK*` names and five `UF_DEBUG_*` names. Move application choices into source and tool choices into arguments. |
| System and Cargo inputs in those paths | 9 | Replace six ambient lookups and three build metadata dependencies. |
| Additional names in installation, CI, tests, benchmarks and repository tools | 37 | Pass arguments to each executable, including nested launches. |

The names below identify existing dependencies to remove. Replacement fields and arguments are proposed unless marked as existing. Paths start at the repository root. Indirect dependencies, stale comments and embedded strings are excluded from the count.

### Uruk application policy

Remove both lookup helpers, `uruk_env` in [core.c](../extensions/uruk/core.c) and `uruk_env_long` in [jobs.c](../extensions/uruk/jobs.c), along with direct reads. Supply the resolved host values to all request and job paths.

| Current inputs | Current behavior and owner | Replacement in ordinary source |
| --- | --- | --- |
| `URUK_ADDR`, `URUK_PORT` | [http.c](../extensions/uruk/http.c) binds `127.0.0.1` and port `8080` by default. | `address` and `port` on `uruk.host`. Keep loopback as the default. |
| `URUK_TITLE`, `URUK_USERS` | [template.c](../extensions/uruk/template.c) supplies the page title. [store.c](../extensions/uruk/store.c) parses a string of development users. | A `title` string and a `users` dictionary of development names and numeric IDs. Keep fixture identities in the test application's code. |
| `URUK_DB` | `jobs.c` selects the SQLite path. `http.c` also uses the variable's presence to trigger recovery before accepting traffic. | `database` names the ledger. Make recovery before serving explicit for durable applications. Test restart even when the path stays at its default. |
| `URUK_POOL_WORKERS`, `URUK_POOLS` | `uruk_pools_boot` in `jobs.c` defaults to two threads and parses names and counts. | `workers` bounds default concurrency. Preserve existing `on` targets with an optional `pools` dictionary of names and limits. Never infer urgency from a pool's name. |
| `URUK_JOB_ATTEMPTS`, `URUK_JOB_LEASE_MS`, `URUK_JOB_WAIT_MS` | `jobs.c` defaults to three attempts, a 30,000 ms lease and a 5,000 ms wait for `result`. | `attempts`, `lease_ms` and `wait_ms`. Waiting may end while the job continues. Lease expiry and retry accounting remain independent. |

Apply the same rule to operational limits currently embedded in C. Examples include `http.c` request sizes, socket timeout, connection reuse and backlog, `store.c` session lifetime and `jobs.c` polling, retry timing and database busy timeout. Expose the policy in code and validate it against physical storage limits. Do not silently clamp a declared worker count to a thread array's capacity.

### Native execution and code generation

| Current inputs | Where they affect execution | Replacement |
| --- | --- | --- |
| `NK_GC_THRESHOLD` | [driver.rs](../comp/src/driver.rs) emits `setenv` even for the existing `--gc-threshold` argument. [07_shared_vars_and_gc_core.inc](../comp/runtime/c/07_shared_vars_and_gc_core.inc) reads it during GC initialization. | Initialize `uf_gc_threshold` directly from `gc_bytes` or the explicit build argument. Preserve the 1 MiB default in [06_garbage_collector.inc](../comp/runtime/c/06_garbage_collector.inc). |
| `NK_GPU_MIN`, `NK_GPU_ARITH_MIN`, `NK_GPU_MATMUL_MIN` | [23_gpu_compute_offloading.inc](../comp/runtime/c/23_gpu_compute_offloading.inc) sets floors of 65,536 elements, 8,388,608 elements and 419,430,400 units of matrix work. | Keep these starting values in code. Allow `gpu_min`, `arith_min` and `matmul_min` for fixed limits, and `--gpu-min`, `--arith-min` and `--matmul-min` for benchmark controls. Base automatic placement on measured costs. |
| `NK_VK_NOPMC` | The large staging copy in the same fragment switches between serial copying and four threads at 64 MiB. | Make copy concurrency and cutoff source values. Use `--copy-threads 1` in a serial-copy control. |
| `NK_WEAVE_DEBUG`, `NK_VK_DEBUG` | [16_weave.inc](../comp/runtime/c/16_weave.inc) emits task timings. Fragment 23 checks Vulkan tracing repeatedly, including during dispatch. | One trace selection per run. Support `weave` and `vulkan` in source and repeated `--trace` arguments in tools. |

Update the consumers of the GPU thresholds together. These include `comp/runtime/c/10_opcode_implementations.inc`, task and region launches in fragment 23, `24_polymorphic_matrices.inc`, `25_vector_ops_elementwise.inc` and `26_vector_operand_normalization.inc`. Preserve the distinction between a cold device, a warm device and an explicit device selection.

**Two paths can lose explicit settings today.** [driver.rs](../comp/src/driver.rs) builds its program cache key without the baked GC threshold, GC disable flag or forced multithreading flag. [uruk.rs](../comp/src/uruk.rs) parses and discards `--device` and supplies an empty runtime setup string and a default GPU plan to code generation. Use the same option resolution and code generation for `nk` and `nk uruk`. Include all code-affecting choices, compiler identity and shader toolchain in cache identity. Verify this by compiling the same input twice with different arguments in the same cache.

### Compiler, packages and permissions

| Current inputs | Affected code | CLI replacement |
| --- | --- | --- |
| `NK_CC` | [cc.rs](../comp/src/cc.rs), including compiler probes | `--cc PATH` for direct, cached, package and Uruk builds. Use the same executable for the probe and invocation. |
| `NKMODPATH`, `NKEXTPATH` | [driver.rs](../comp/src/driver.rs) manifest lookup and [ext.rs](../comp/src/ext.rs) lookup and listing | Repeat `--mod-dir DIR` and `--ext-dir DIR` in search order. Pass them to `nk ext` and every compiler entry point. |
| `NKPKG_HOME`, `NK_CACHE_DIR`, `NK_CACHE_BYTES` | [pkg.rs](../comp/src/pkg.rs) store, tool registry and shims, [cache.rs](../comp/src/cache.rs) program cache and eviction | `--pkg-home DIR`, `--cache-dir DIR`, `--cache-bytes N`. Carry the selected paths through installation, compiler self-invocation and tool execution. Keep the private cache and its 512 MiB default bound. |
| `NK_SANDBOX_CONFIG` | [build.rs](../comp/build.rs) reads the policy and subscribes to environment changes. [driver.rs](../comp/src/driver.rs) includes the generated constant. | A build entry point takes `--bake-sandbox PATH` and prepares the existing policy as a build input before invoking Cargo. Preserve the restricted `nks` default. |
| `NK_CAP_CEILING` | `pkg.rs` and `uruk.rs` write the ceiling. [sandbox.rs](../comp/src/sandbox.rs) emits its initialization. [05_runtime_ceiling.inc](../comp/runtime/c/05_runtime_ceiling.inc) reads it. | Keep the existing `nk run --policy` interface. The launcher resolves an explicit `--cap-ceiling` before user arguments. Apply the intersection with baked grants before any code runs. `none` denies all. Reject malformed or duplicate values. |

**Preserve the permission check when replacing the transport.** The Uruk development and test commands currently pass an empty ceiling, while the separate Uruk code generator omits the normal `c_bake` call that emits `uf_rt_ceiling()`. Verify effective permissions inside the generated program. Test that a denied operation stays denied even if ordinary application arguments resemble launcher flags.

### Compiler diagnostics

Replace the individual switches with repeatable `--trace PHASE` arguments. Keep the existing `--dump-ir` interface for program images. All paths in this table are under `comp/src/`.

| Current inputs | Readers | Trace phases |
| --- | --- | --- |
| `NK_DBG_HOIST`, `NK_DBG_ANON`, `UF_DEBUG_PARSE`, `NK_DEBUG_PARSE` | `parse.rs`, `driver.rs` | `hoist`, `anonymous`, `parse`, `merge` |
| `NK_DEBUG_SCOPE`, `NK_DEBUG_INS`, `NK_DEBUG_STRICT` | `front/scope.rs`, `front/strict.rs` | `scope`, `instructions`, `strict` |
| `NK_DEBUG_EMIT`, `NK_DEBUG_REG`, `UF_DEBUG_TYPES` | `gen.rs` | `emit`, `registers`, `types` |
| `UF_DEBUG_TASK`, `UF_DEBUG_TASK2`, `NK_DUMP_INS` | `compute.rs` | `tasks`, `task-detail`, `compute-ir` |
| `UF_DEBUG_REGION`, `NK_DEBUG_REGION`, `NK_DEBUG_REGION2` | `compute.rs` | Both region aliases select `regions`. Use `region-detail` for declined candidates. |

### System and build inputs

| Existing dependency | Where it enters | Replacement |
| --- | --- | --- |
| `HOME`, `XDG_CACHE_HOME` | `cache.rs`, `driver.rs`, `ext.rs`, `pkg.rs` and `sandbox.rs`, including a test that changes `HOME` | Pass explicit directory arguments. Resolve default home and cache locations through OS account APIs. Pass a test home directly to the expansion function. Keep `~` expansion consistent. |
| `TMPDIR` | `compute.rs` shader cache and `sandbox.rs` default workspace | Use `--shader-cache-dir` and `--work-dir`. A scratch location must never silently add a sandbox grant. Preserve explicit `--workspace` restrictions. |
| `USER`, `USERNAME` | `pkg.rs` approval attribution | Use the OS account identity or record the approval mode. A caller-supplied name conveys no authority. |
| `RUST_BACKTRACE` | `driver.rs` saves, changes and restores the variable on a child process. | Keep `--compiler-backtrace` and its full mode. Capture and format the compiler's own backtrace directly. |
| `OUT_DIR`, `CARGO_PKG_VERSION`, `CARGO_MANIFEST_DIR` | `comp/build.rs`, `driver.rs`, `uruk.rs`, `front/uruk.rs` and `spec_contract.rs` | Remove project reads of Cargo metadata from build scripts and macros. Pass output and fixture roots as arguments to the build and test tools. Derive version identity from the existing package manifest or built artifact. |

### Build, test and installation callers

Follow each argument through every launcher. Report the effective options on failure with sensitive values redacted. This includes callers that only write variables and would be missed by searching for reads.

| Caller | Dependency to remove | Argument flow |
| --- | --- | --- |
| [Uruk command driver](../comp/src/uruk.rs) | `dev` sets `NK_CAP_CEILING`. `test` also sets `URUK_PORT`, `URUK_DB` and `URUK_POOLS`. | Pass `--cap-ceiling none`, `--port`, `--database` and `--workers` to the test host. Use `--work-dir` for disposable state. With `--port 0`, let the host bind once and report its actual port. |
| `extensions/uruk/tests/host.sh` and `template.sh` | `PORT`, `KEEP`, `ASAN`, `ASAN_OPTIONS`, `URUK_PORT` and `NK_GC_THRESHOLD` | Accept `--port`, `--keep`, `--asan` and `--leak-check`. Forward `--gc-threshold 65536` to the compiler for the C emission and normal build paths. Select sanitizer defaults in the test build from the arguments. |
| `extensions/uruk/tests/jobs.sh` and `weave.sh` | The preceding controls plus `URUK_DB` and `URUK_POOLS`. The second weave host also uses `PORT2`. | Use the same flags plus `--database`, `--workers` and `--second-port`. Preserve the one-worker jobs gate, two-worker weave gate, restart ledger and independent second host. |
| `extensions/uruk/tests/labels.sh`, `browser.sh` and `browser.mjs` | `PORT`, `URUK_PORT`, `CHROME` and `NK`. The browser driver also copies the parent environment and sets `URUK_DB` and `URUK_POOLS`. | Pass `--nk`, `--chrome`, `--port` and the fixture URL explicitly. Propagate the chosen compiler into the nested build. Pass the ledger and worker options to every spawned fixture. |
| `comp/tests/conformance.sh`, `comp/tests/pkg_gate.sh` and [qc/unix.py](../qc/unix.py) | `NKEXTPATH`, `NKPKG_HOME`, `NK_CAP_CEILING` and copied parent state. The package gate also resolves a path from `PWD`. | Pass `--ext-dir`, `--pkg-home` and `--cap-ceiling` on every relevant invocation. Resolve binary paths from explicit arguments before changing directory. Test restricted, empty and omitted ceilings separately. |
| [comp/tests/urukcli.sh](../comp/tests/urukcli.sh) | `NODE` chooses the executable. The shell passes the client module to inline JavaScript through `MODULE`. | Accept `--node PATH`. Pass the module path after the script and read it from `process.argv`. |
| `trans/run_tests.sh` and `trans/tests/gnu/run.sh` | `UF` and `TRANS` choose the binaries. | Accept `--nk PATH` and `--trans PATH` before the selected tool names. |
| [install.sh](../install.sh) | `NK_INSTALL_DIR`, `NK_INSTALL_REF`, `NK_INSTALL_ARCHIVE`, `NK_INSTALL_SOURCE_DIR`, `HOME`, `PATH`, `DEBIAN_FRONTEND` and `CARGO_TARGET_DIR` | Accept `--install-dir`, `--ref`, `--archive`, `--source-dir`, `--cargo`, `--target-dir` and `--non-interactive`. Invoke the selected tool paths directly. Use package-manager arguments and Cargo's `--target-dir`. |
| [Build workflow](../.github/workflows/build.yml) and [Unix QC workflow](../.github/workflows/unix-qc.yml) | `CARGO_TERM_COLOR`, `GITHUB_WORKSPACE`, `RUNNER_TEMP`, `IMAGE`, `PLATFORM`, `ARCHIVE`, `INSTALL_PYTHON`, `C_COMPILER`, installer variables, `ASAN_OPTIONS` and `PATH` edits using `HOME` | Expand runner and matrix values directly into quoted command arguments. Pass `--color`, `--cc`, paths and installer flags through CI and containers. Replace Docker environment forwarding with entry-point arguments. Pass the README check its compiler path through argv. |

**Scratch space is also an input.** Pass `--work-dir DIR` through the runners. Create unique children beneath that directory. Cover `mktemp` in the installer and shell gates, including `comp/tests/emit_snapshot.sh`, `runtime_check.sh`, `urukplan.sh`, `urukcli.sh` and `extensions/uruk/tests/template_invalid.sh`. Cover Rust `temp_dir()` in `pkg.rs` and the cache, C compiler and extension unit tests, Python temporary directories in QC and CI, and Node `tmpdir()` in `browser.mjs` and `web/tests/run_js.cjs`. Keep platform defaults such as `TMPDIR`, `TMP` and `TEMP` out of path selection.

### Benchmarks and repository tools

- **GPU benchmarks.** [bench/run.py](../bench/run.py) launches the C++ cases through `env` to supply `UF_SPV_DIR`. [gpucomp.c](../bench/src/_gpu/gpucomp.c) reads it. The loop stops on a null first directory, so it can skip the intended current-directory fallback. Pass `--shader-dir DIR` through each binding to the loader. Replace `UF_DEVICE` with `--device` in the matrix drivers ([C++](../bench/src/matmul/matmul_gpu.cpp), [JavaScript](../bench/src/matmul/matmul_gpu.js), [Python](../bench/src/matmul/matmul_gpu.py), [Rust](../bench/src/matmul/matmul_gpu.rs)) and options pricing drivers ([C++](../bench/src/blackscholes/blackscholes_gpu.cpp), [JavaScript](../bench/src/blackscholes/blackscholes_gpu.js), [Python](../bench/src/blackscholes/blackscholes_gpu.py), [Rust](../bench/src/blackscholes/blackscholes_gpu.rs)). Record the device and shader paths per run.
- **Context-paging tools.** Under `agents/skills/activated/context-paging/scripts/`, `cpcommon.py`, `cp_subscribe.py`, `cp_page_out.py` and `cp_topic.py` use `CP_PROJECT`, `CP_DB`, `CP_SESSION`, `CP_HARNESS`, `CP_TAGS`, `CP_TOPIC`, `CP_CONFIG_HOME`, `XDG_CONFIG_HOME` or home expansion. Pass `--project`, `--db`, `--session`, `--harness`, repeated `--tag`, `--topic` and `--config-home` through the scripts and the [Codex](../agents/skills/activated/context-paging/references/codex-hooks.md) and [Kimi](../agents/skills/activated/context-paging/references/kimi-hooks.md) hook examples. Update the session command help and skill instructions at migration.

### Inherited behavior and generated artifacts

**Child processes.** Audit executable lookup and inherited state even where there is no named lookup. This includes `cc.rs`, shader compiler probes in `compute.rs`, package fetchers and shims in `pkg.rs`, program launches in `driver.rs` and `uruk.rs`, [native shell operations](../comp/runtime/c/18_shell_ops.inc) and [Node subprocesses](../comp/runtime/js/runtime.js). Launch with an empty environment and resolved executable paths. Provide explicit tool arguments such as `--cc` and `--shader-compiler`. Apply the same rule to web builds, benchmark drivers, Python, Node, shell gates and CI. Avoid relying on `PATH` selection through shebangs or shell lookups.

**Local time.** Native `time` and `timef` in `comp/runtime/c/28_time_ops.inc` use local calendar conversion. Uruk logging in `core.c` and benchmark timestamps also depend on local time. Remove implicit `TZ` dependence with an explicit time basis in application code and a `--timezone` argument for tooling. Specify and test any change to existing time semantics.

**Coverage.** The audit scanned 501 text files and checked 36 binary benchmark artifacts for embedded names across tracked and non-ignored untracked paths. Eight Nmerkar benchmark binaries still contain `NK_GC_THRESHOLD`. GPU objects, bindings and old `.broken` binaries also carry obsolete controls. Rebuild from corrected sources or retire obsolete outputs. Regenerate the web bundle through `web/build.sh`. A string in a binary establishes that the reference exists. It does not prove that the binary uses it during a run.

The JS `run(env)` object in `web/nk.wrapper.js`, `web/nk.js` and `web/tests/run_js.cjs` carries explicit arguments, stdin and fixture files. Node's `napi_env` is an API handle. Neither reads process variables. Shell locals assigned from positional arguments are also distinct from inherited settings.

### Completion checks

1. Check the scanner against known reads, a wrapper, generated C, a child-process assignment and shell exports. Require zero project-owned environment settings in source, emitted programs, tests, installers and workflows. Check indirect lookups and inherited process state separately.
2. Run the same source and explicit arguments under different parent environments. Compare resolved plans, generated code, capability masks, result types and values. Verify the compiler never forwards unrelated parent state. Test tools receive their settings only through argv.
3. Vary one source value or CLI argument at a time, reuse the cache and verify the expected change. Include GC, compiler selection, device selection, host concurrency, recovery and tracing. Verify arguments after `--` reach the user program intact.
4. Update `SPEC.md`, `README.md`, `AGENTS.md`, CLI help, extension diagnostics, `extensions/uruk/uruk.nkext`, the Uruk proposal, fixture comments and test instructions alongside implementation. Remove the stale `UF_GPU_MIN` spelling in `comp/tests/t13_compute.n`. Retain historical descriptions as history.
