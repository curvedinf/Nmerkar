# Nmerkar (nk)

Nmerkar is a postfix language for small, AI-authored data-processing tools.
It compiles to native code or JavaScript and includes garbage collection, C FFI,
and sandboxing.

## Quick start

```sh
curl -fsSL https://raw.githubusercontent.com/curvedinf/Nmerkar/main/install.sh | sh
nk '"Hello!" print'
```

Supports Linux (x86_64, ARM64, ARMv7) and macOS (ARM64, Intel). Installs `nk`,
`nks`, and the C compiler and libraries required to run Nmerkar programs.

## Who was Enmerkar?

Enmerkar was a Sumerian ruler credited with inventing writing; the legend tells
of riddles too long for a messenger to remember.

## Language Attributes

| Attribute | Nmerkar |
|---|---|
| Specialization | Throwaway data processing tools |
| Execution | Native via C; JavaScript via `--emit-js` |
| Style | Forth-like postfix but no stack manipulation |
| Block control | Implicit (no brackets) |
| Typing | Dynamic and weak default, optional per value strictness |
| Memory | Garbage collected |
| Library Ecosystem | C FFI (C, C++, Rust via C ABI) |
| Primitives | int, float, bool, byte, str, ptr |
| Data structures | list, dict, arr, tensor, chan, atom, obj, bitmap, bloom, iter |
| Concurrency | Channels, threads, dataflow DAGs with fanout |
| Built-ins | Regex, JSON, shell, I/O, streaming, tensor math |
| GPU Acceleration | Eligible tensor ops with automatic Vulkan offload |

### Tokens to write (fewer = cheaper LLM calls)

| | Nmerkar | C++ | Rust | Python | Node.js |
|---|---|---|---|---|---|
| logextract | **301** | 846 | 667 | 329 | 437 |
| analytics | **241** | 793 | 756 | 366 | 471 |
| mandelbrot | 179 | 189 | 216 | **163** | 165 |
| spectralnorm | 376 | 350 | 487 | **333** | 390 |
| matmul | **138** | 244 | 278 | 172 | 235 |
| blackscholes | **664** | 764 | 834 | 748 | 749 |
| nqueens | **257** | 309 | 349 | 267 | 274 |
| bfs | **381** | 480 | 497 | 397 | 436 |
| dynamicgraph | 349 | 436 | 423 | **303** | 369 |
| **total** | **2886** | 4411 | 4507 | 3078 | 3526 |

Token counts use the **Qwen3** tokenizer (151,643 vocab).

### Speed (CPU only, seconds, lower = faster)

| | Nmerkar | C++ | Rust | Python | Node.js |
|---|---|---|---|---|---|
| logextract 510 MB | 0.47 | **0.41** | 0.70 | 3.67 | 2.95 |
| analytics 512 MB | 1.04 | **1.02** | 1.72 | 4.50 | 3.42 |
| mandelbrot | 0.06 | **0.05** | 0.05 | 4.24 | 0.07 |
| spectralnorm | 1.09 | 1.11 | **1.08** | 48.83 | 1.57 |
| nqueens N=11 | 0.02 | 0.01 | **0.01** | 1.46 | 0.04 |
| bfs CSR n=1M | 0.09 | **0.03** | 0.05 | 1.31 | 0.07 |
| dynamicgraph n=1M | 0.44 | **0.16** | 0.30 | 1.51 | 0.39 |
| matmul N=512 | 0.03 | 0.03 | **0.02** | 0.15 | 0.13 |
| blackscholes N=2M | 0.05 | 0.04 | **0.04** | 0.17 | 0.07 |
| **total** | 3.33 | **2.85** | 3.97 | 65.84 | 8.70 |

Performed on AMD Ryzen 7900x3D.

### GPU offloading (seconds, lower = faster)

| workload | CPU (`--device cpu`) | GPU (`--device vk0`) |
|---|---|---|
| matmul N=2048 | 1.56s | **0.26s** |
| blackscholes N=32M | 0.61s | **0.21s** |

Performed on AMD Radeon 7900 XTX.

## Usage

```sh
nk '"Hello Nmerkar!" print'  # run an inline program (cached)
nk prog.n                    # compile + run (cached)
nk -c prog.n -o hello        # compile to a standalone binary
nk --emit-c prog.n           # dump the generated C
nk --to-text prog.nd         # convert dense → text
nk somedir/                  # directory mode (main + init threads)
```

Text (`.n`) is the default encoding; dense (`.nd`) is an experimental
token-optimized encoding.

## Language Basics

The mental model in eleven rules. Function-level details and the full op
reference are in [`SPEC.md`](SPEC.md).

**1. Postfix dataflow.**

```nmerkar
3 4 add print    ; 7
```

**2. Named variables and comments.**

```nmerkar
5 total!         ; store 5
total print      ; read and print 5
; a semicolon starts a comment
```

**3. Every store passes its value through; `consume` discards it.**

```nmerkar
5 3 sub d! d mul print    ; 4: d = 2, and d! leaves 2 on the stack
```

**4. Built-in containers and utilities.**

```nmerkar
true print                       ; true
1 true structural_equal print    ; 0: types matter
{"a" 1 "b" 2} "a" get print    ; 1
[1 2 3] length print           ; 3
"{\"ok\":true}" parse_json "ok" get print    ; true
```

**5. `set` returns the stored element, not the container.**

```nmerkar
[1 2 3] nums! consume    ; discard the pass-through list
nums 1 99 set print      ; 99
nums print               ; [1, 99, 3]
```

**6. Render containers with `print` or `to_json`.**

```nmerkar
[10 99 30] print           ; type-aware: [10, 99, 30]
[10 99 30] to_json print   ; JSON: [10,99,30]
```

**7. Destructuring is explicit `#`.**

```nmerkar
[10 20] a# b# consume
a b add print            ; 30
```

**8. Labels are the functions.**

```nmerkar
3 'sq print                  ; 9
ret
sq: x!
  ret x x mul
```

**9. Blocks drive control flow and callbacks.**

```nmerkar
[1 2 3] : 2 gt ret filter print    ; [3]
3 : i! i print ret for             ; 0, 1, 2
```

**10. Parallel pipelines with `weave`.**

```nmerkar
weave
  a:
    ret 1
  b: a!
    ret a 2 add
run b print                  ; 3
```

**11. Compile and run.**

```sh
nk -c prog.n -o hello
./hello
nks --policy pure prog.n
```

## Examples

### Shopping list

```nmerkar
["apples" "bread" "milk"] groceries!      ; Create a shopping list with a list literal.
groceries "eggs" append consume           ; Add eggs to the list in place.
groceries length print                    ; Print how many items to buy.
groceries 0 get print                     ; Print the first item.
groceries print                           ; Print the complete shopping list.
```

### Loop and helper

```nmerkar
0 total!                                   ; Start the running total at zero.
3 add_order for                            ; Run add_order with indexes 0, 1, and 2.
total print                                ; Print the total cost of all three orders.
ret                                        ; Finish the main program before the helper blocks.
add_order: index!                          ; Give each loop index a name.
  index 1 add 'price total add total! ; Price one more item than the index, then add it to the total.
  ret                                      ; Return to the loop.
price: quantity!                           ; Define a reusable helper that receives a quantity.
  ret quantity 5 mul                       ; Return the quantity times the $5 unit price.
```

### Weave

```nmerkar
"weave-prices.txt" "10\n20\n30" write_file            ; Write three sample prices to a file.
weave                                               ; Begin a task graph.
  prices:                                           ; A task: a block-level label.
    "weave-prices.txt" list collect_price file_fold_lines values! ; Stream file lines into a list.
    ret values float tensor                         ; Turn the parsed prices into a float tensor.
  collect_price: values! line!                       ; A function task: its binds don't name
    ret values line parse_float append              ; tasks, so it stays a callable helper.
  discounted: prices!                               ; prices! makes this task depend on prices.
    ret prices 0.9 mul                              ; Apply a 10 percent discount to each price.
  total: discounted!                                ; Wait for the discounted tensor.
    ret discounted sum                              ; Sum the discounted prices.
run total "%.2f" format print                       ; Run the graph and print 54.00.
```

### Saved and edited weave

```nmerkar
weave
  prices:
    ret [10.0 20.0 30.0]
  discounted: prices!
    ret prices 0.9 mul
save w!                                             ; w holds the Weave value
'w.check print                                      ; dependency order
'w.run print                                        ; results: {prices: [...], discounted: [...]}
: v! v 2 mul ret f!                                 ; an anonymous fn cell
consume
{"name" "taxed" "fn" f "in" ["discounted"] "count" 1} 'w.add consume
'w.run "taxed" get print                            ; [18 36 54]
ret
```

### Shell argv

```nmerkar
["printf" "hello"] shell 0 get print    ; hello, without /bin/sh or quoting
```

## Functions

| | define (a value) | call |
|---|---|---|
| named | `sq:` | `'sq` |
| anonymous | `:` … `ret` | `':` … `ret` |

### Named labels

```nmerkar
3 'price print                    ; 15
ret
price: quantity!
  ret quantity 5 mul
```

### Fn values and dynamic calls

```nmerkar
sq h! consume
[1 2 3] h array_map print         ; [1, 4, 9]
5 'h print                        ; 25
ret
sq: x!
  ret x x mul
```

### Anonymous functions

```nmerkar
[1 2 3] : 2 mul ret array_map print       ; [2, 4, 6]
[1 2 3] : 2 gt ret filter print           ; [3]
[1 2 3] : x! x x mul ret array_map print  ; [1, 4, 9]
: 42 ret spawn ch!
ch dequeue print                          ; 42
ret
```

### Immediate anonymous calls

```nmerkar
[3 4] ': add ret print            ; 7
[3 4] ': a! b! a b add ret print  ; 7
: x! x x mul ret sqf! consume
[7] sqf apply print               ; 49
ret
```

## Extensions

Extensions add ops through a `<name>.nkext` manifest; `use "name"` loads
its C and, when provided, JavaScript fragments.

```text
; uruk.nkext (excerpt)
link sqlite3
op page 2 0 usage "route handler →"
c page.c
asset client client.js
```

```nmerkar
use "uruk"
"/" home public page
ret serve
home:
  "<h1>Hello</h1>" ret html
```

```sh
nk ext
nk ext uruk
cd extensions/uruk/examples/notes
nk main.n  # open http://127.0.0.1:8080/ and sign in as alice
```

See [SPEC.md](SPEC.md#extensions) for the full manifest format, capability
gates, and trust boundaries.

## Sandboxing

`nk` is unrestricted; `nks` bakes a capability policy (default: `data`).

```sh
nks --caps
nks --policy web fetch.n
nks --allow proc --workspace . prog.n
```

A `.ufs` file can restrict capabilities:

```ufs
[policy pure]
deny fs.* proc ffi.* raw.* host.argv
```

```nmerkar
"fs.read" cap print    ; 0 under pure, 1 when fs.read is allowed
```

See [SPEC.md](SPEC.md#sandboxing-and-capabilities) for policies, workspaces,
and tightening configs.

## Automatic GPU Acceleration

Eligible tensor operations use Vulkan automatically when tooling and a device
are available:

```nmerkar
[2 2 1.0 0.0 0.0 1.0] float tensor a! consume
[2 2 1.0 2.0 3.0 4.0] float tensor b! consume
a b mul print
```

```sh
nk bigmatmul.n          # auto: GPU when the static estimate says it wins
nk --device cpu prog.n  # never offload
nk --device vk0 prog.n  # pin a specific Vulkan device
```

## Transpiler

`trans/` is a standalone Rust C-subset → Nmerkar transpiler. It emits readable
`.n` source for the normal `nk` pipeline.

```c
// hello.c
#include <stdio.h>

int main() {
  int i = 1;
  int sum = 0;
  while (i <= 3) {
    sum = sum + i;
    i = i + 1;
  }
  printf("sum=%d\n", sum);
  return 0;
}
```

```sh
cargo build --release --manifest-path trans/Cargo.toml
trans/target/release/trans hello.c > hello.n
nk hello.n
```

```text
sum=6
```

Multiple C files can be translated in one invocation, in argument order:

```sh
trans/target/release/trans \
  trans/tests/gnu/wc/wc_main.c trans/tests/gnu/wc/wc_wc.c \
  > wc.n
```

The supported subset includes `int`, `char`, `char*`, local variables,
functions, conditionals, loops, assignments, `++`/`--`, and the documented
libc calls. Deliberate omissions include `switch`, arrays (except `char*`
byte indexing), structs, enums, non-`char` pointers, `long`/`float`/`double`,
`goto`, and preprocessor directives. `&&` and `||` evaluate both operands.

```sh
cargo test --manifest-path trans/Cargo.toml
bash trans/run_tests.sh
bash trans/tests/gnu/run.sh wc
```

Generated multi-file tools are in [`examples/gnu/`](examples/gnu/). The complete
subset, libc mappings, and emission model are in
[`trans/README.md`](trans/README.md).

## Packages

Install from GitHub, HTTPS, or a local directory. Installation pins exact bytes
in `.nk/lock`; compiling never fetches.

```sh
nk install gh:curvedinf/lib      # fetch + approve + pin
nk install .                     # reconcile pins and tools
nk install . --locked            # verify-only
```

```nmerkar
use lib1 "gh:curvedinf/lib@v1.2" allow fs.read   ; alias + least privilege
use lib2 "gh:curvedinf/lib@v2"                   ; zero privileges

entry:
  21 'lib1:double print                          ; alias:name
  _offset lib1:Point.x print                     ; qualified struct field
  ret
```

Publishers can sign pinned roots with Ed25519:

```sh
nk pkg keygen                                     # once — keep the seed private
printf '%s' "$(grep lib .nk/lock | sed 's/.*root=//')" | nk pkg sign $SEED > nk.sig
```

Signatures are verified before approval; signed-to-unsigned changes are drift.

`nk.pkg`:

```text
bin hello = main.n
```

`.nk/tools`:

```text
tool hello = gh:u/r grant proc
```

```sh
nk install gh:curvedinf/tool --grant proc
hello world                                       # install grants
nk run hello --policy data world                  # tighter, per run
nk install . --locked
nk .
```

A `use` without grants has zero privileges. `--locked` rejects drift, and
`NK_CAP_CEILING` or `nk run --policy` can restrict capabilities further.
Full rules: [SPEC.md](SPEC.md#packages).

## Observability

Runtime errors include the source site on both targets:

```text
nk: L<line> [label] <message>
nk: mb:L3 [pubf] DIV: division by zero
```

```nmerkar
; debug.n
entry:
  100000 v0!
  timer v1!
  v0 2 mul v0!
  timer v2!
  v2 v1 sub "elapsed=%d ns" format print
  v0 dbg                         ; peek at stderr
  v0 0 gt check                  ; assert
  memstats v3!
  v3 "gc" get "gc collections=%d" format print
  ret
```

```sh
nk debug.n
nk --profile prog.n     # per-label call counts and time
nk --coverage prog.n    # per-label hit counts
nk -D prog.n            # all-thread crash dump
```

`dbg`, `check`, `timer`, and `memstats` work on both targets. Profiling,
coverage, and the all-thread dump are native-only. See
[SPEC.md](SPEC.md#debugging-and-profiling).

## Javascript Compiler

```sh
nk --emit-js prog.n -o prog    # writes prog.js
node prog.js
```

```html
<script src="nk.js"></script>
<script>
  nk.compile(src).then(function (prog) { return prog.run(); })
    .then(function (r) { out.textContent = r.output + r.err; });
</script>
```

```js
const nk = require("./web/nk.js");
nk.compile('"Hello!" print')
  .then(prog => prog.run())
  .then(result => console.log(result));
```

`prog.run()` accepts an optional environment with `argv`, `stdin`, and `fs`
hooks and resolves to `{output, err, error, rc}`. Rebuild the browser bundle
with `sh web/build.sh`; `web/example.html` is a runnable example.

The parity suite compares native and JavaScript stdout, stderr, and exit codes:

```sh
bash web/tests/run_tests.sh
```

`--profile`, `--coverage`, and the all-thread crash dump are native-only;
`memstats` reads zeros on the JavaScript target.

## Documentation

Full language spec (every opcode, semantics, encoding rules) in
[`SPEC.md`](SPEC.md).

## Status

Experimental, under active development.
