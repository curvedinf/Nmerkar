# Nmerkar Specification

Nmerkar is a language based on a **managed hidden stack**, compiled to C then native
via `cc`, designed for LLM-authored one-off scripts (low token count, fast,
reliable). Values flow through named local/shared variables, literal constants,
and the return value of the immediately preceding op. The data stack still exists
as the runtime execution substrate, but it is managed by the compiler and runtime;
the programmer never sees or manipulates it directly. Programs are postfix
(execution order), no expression syntax.

Design pillars: small orthogonal opcode set; uniform container protocol by tag
dispatch; algorithmic efficiency by default (typed arrays, autovectorized C
loops, open-addressing hashes, Timsort, streaming channels); structured control
flow; self-contained scripts (file I/O, argv, shell-out, regex, JSON in core);
garbage-collected (scripts never `free` managed objects).

## Revision status

Current revision: **v16.2**. The recent revisions, oldest first:

**v15.2** adds **@Type methods with type dispatch** (SPEC "Methods"):
data-owned processes — `@Type label:` declares a method in the type's
namespace (dispatch-only, one implementation per (type, name), any TU can
extend any type including built-in tags), `'recv.method` dispatches on the
receiver's type (the dotted form is the one call form). Also adds packages:
schemed `use` sources (`gh:` / `https:` / `path:`) with `:` namespacing
under use aliases, per-use-site capability grants (zero by default,
compile-gated) plus the `NK_CAP_CEILING` runtime ceiling, `.nk/lock` +
approvals with Ed25519 publisher signing, tool bins compiled at install with
`nk run` policy ceilings, and the `nk install` command family — see
"Packages" and "Methods" (backward compatible: bare `use "name"` local mods
are unchanged; grant clauses and `@Type` are new syntax). Not backward
compatible with v15 (stores pass through everywhere — a shared store no
longer consumes its value, removing the local/shared stack-effect
asymmetry; destructuring is explicit `#` — a bind run after a multi-return
op is now a plain store of the whole value). v15.1 also uniformizes
**vector-op operand coercion** (a collection operand normalizes to a typed
array at the op boundary — see "Collection coercion") and **retires the
eight arithmetic alias opcodes** `scalar_add`/`scalar_sub`/`scalar_mul`/
`scalar_div` and `array_add`/`array_sub`/`array_mul`/`array_div` (slots
128–135), which were parser aliases of the core `add`/`sub`/`mul`/`div`.

**v16** (the migration campaign, in progress) makes **78 built-in ops
automatic methods** (SPEC "Built-in methods") and turns **code into a
value**: `'name` is the call form (retiring the `_call` spelling), a bare
label name is an implicit **fn** reference (tag 22, retiring `_addr`), every
callback-taking op accepts a fn cell from the stack, and **anonymous
functions** — `:` body `ret` defines one inline, `':` body `ret` applies it
to a list argument vector via the revived `apply` op (slot 41). The result
is the `'`-only call surface: `'x` on a variable holding a fn cell is a
dynamic call (the cell's declared arity takes the stack below), and
`'recv.method` is self-applying — the `send` and `call` ops are retired
(slot 128 and 25; bare tokens are lex errors with remedies). One operator
executes any function. See "Label parameters" and "Anonymous functions".
Not backward compatible with v15.2 source using `_call`/`_addr` or quoted
callback references.
**v16.2** adds the **inline-tools quartet** (all backward compatible):
`walk` (slot 1, revived from `dup`, glyph 🐾) — `root pattern → list` of
sorted full paths of regular files whose basename matches an fnmatch pattern
(capability `fs.read`, so directory work needs no `proc` grant — SPEC
"Script I/O"); the `shell` **argv list form** (`["find" "." "-name" "*.rs"]
shell` execs argv directly — no `/bin/sh`, no quoting — same
`[stdout, stderr, status]` result); **label-placement independence** — the
parser hoists top-level label bodies behind the main flow, so `pc 0` is
always the main code and a label's `ret` can never absorb following main
code (SPEC "Names, labels, and variables"); and the CLI flags `-e/--eval`
(explicit inline source) and `--allow CAPS` (a human grant that restores a
policy-denied capability for one invocation; `--sandbox` tightening still
wins — SPEC "Sandboxing and capabilities").
Per-operation history is in `SPEC_HISTORY.md`; this document is the current
specification only. Opcode totals are kept in lockstep with
`comp/src/lex.rs` by a compiler unit test (`comp/src/spec_contract.rs`), so
the counts in this file cannot drift from the implementation silently.

## Source encodings

Text is the default encoding. Two encodings, identical semantics, auto-detected:

- **Text** (`.n`) — lowercase ASCII mnemonics, whitespace-delimited. The
  default: use it for everything you save, share, or run inline.
- **Dense** (`.nd`) — **experimental**: single-token emoji glyphs, one glyph
  per op. Optimized for the Qwen3-0.6B tokenizer (every opcode glyph, v-space
  atom, and l-space atom is a single token). Opt in only for token-critical
  one-off scripts.

**Detection:** any char ≥ U+13000 → dense; else text (the default). `.n` /
`.nd` extensions are conventional, not required. Inline source and stdin use
the same detection. MTU files may mix encodings freely (per-TU
auto-detection).

### Dense Unicode spaces

| space | range | contents |
|-------|-------|----------|
| opcodes | U+1F300+ (emoji) | 222 slots (0..221), 199 live (199 with dense glyphs; every live op is glyphed) |
| v-space | U+1F941+ interleaved with other emoji | variable/label name atoms, runs fold |
| l-space | U+1F130+ (enclosed alphanumerics) | base-64 digit atoms (self-evaluating numbers) |
| delimiters | U+13100..U+13108 | chat-template delimiters, stripped pre-compilation |
| type glyphs | U+13110..U+13117 | int, float, ptr, byte, void, handle, str, bool |
| v15 syntax glyphs | 🏷 U+1F3F7, 📏 U+1F4CF, 📍 U+1F4CD, 📦 U+1F4E6, 🎭 U+1F3AD | label-def marker + the four immediate tag glyphs (below) — each a single token |

Glyph assignments are in `comp/src/lex.rs` (`OP_GLYPHS`, `V_SPACE`, `L_SPACE`).

## Comments and strings

`;` starts a line comment in both encodings. `"..."` is a string literal with
escapes limited to `\n \t \r \0 \\ \"` (any other `\x` copies x literally).
A bare `"..."` self-evaluates (a string handle is the value).

## Numbers (l-space grammar)

l-space atoms are base-64 digits: the 64 codepoints of the `L_SPACE` table
in `comp/src/lex.rs` (U+1F130..U+1F1FD, each a single token); an atom's digit
value is its index in that table (0..63).

```
number := ['-'] lrun ['.' lrun] ['e' ['-'] lrun]
lrun   := one or more l-space atoms, big-endian
```

- Bare `lrun`: self-evaluating big-endian base-64 unsigned int (becomes int
  cell; overflow past u64 is a compile error).
- `lrun '.' lrun`: fixed-point (`d1/64 + d2/4096 + …`), becomes f64 cell.
- `'e' ['-'] lrun`: multiplies by 10^exp (decimal scientific). Any number with
  `.` or `e` is a float cell.
- Leading `-`: negates (always a sign).
- `LIT` also accepts ASCII decimal/hex (`0x..`)/float literals (including
  negatives) and type keywords, and also accepts an l-run number after it.
- `--to-dense` emits a float as l-space `lrun '.' lrun` when `ip + frac` is
  bit-identical to the f64; otherwise it uses `LIT` plus an ASCII literal.
- Two adjacent l-runs fold into one number; generators must put whitespace
  between distinct numeric literals.

A stray `.` is a lexer error; a `-` not followed by an l-run is a lexer error
("stray '-' — use `sub`"). `e` begins an exponent only immediately after an
l-run; elsewhere it begins an ASCII identifier.

## Names, labels, and variables (v-space)

A run of v-space atoms folds into one name. Whitespace must separate two
adjacent v-runs meant to be distinct.

Variable semantics (v15.1 — uniform pass-through):
- `<name>!` — store into a **local** (call-scoped, fresh frame per CALL) or
  **shared** variable and leave the value on the hidden stack for chaining.
  The store passes through in both scopes (v15.1 removed the shared-consume
  asymmetry of v14/v15).
- A bare `<name>` — **implicit load**: the value of the local (or shared) variable.
  The v14 `<name>@` varget suffix is removed; writing it is a lex error.
- A name assigned in a TU's straight-line top level (before its first label)
  declares a **shared** variable; inside label bodies the plain name then
  reads/writes that shared var. See "Shared variables" below.
- A v-run after CALL/`'` is a label **reference**.
- A label **definition** is `name:` (text) or `name` + 🏷 (dense); the v14
  colon-less dense label definition is removed — a bare v-run now loads a
  variable. ASCII `name:` works in both encodings.
- IMPORT/EXPORT/EXTERN/MACRO/STRUCT names remain ASCII.
- Bare-name resolution order at parse time: internal `@`-sentinel, then macro
  expansion, then implicit load — and, since v16, an unassigned read whose
  name is a **label** resolves to that label's fn cell (see "Label
  parameters"). Storing into a macro's name is a compile error (macros take
  precedence over loads; rename one of the two). Storing into a label's
  name is a compile error (one name, one meaning).

Local variables exist from first assignment until the nearest enclosing RET.
if/while/for body labels are continuations that share the caller's frame.
Compile-time scope checks: a plain name assigned (non-param) in more
than one label body is an error — the bodies are distinct frames, so the
writes would not alias; declare it shared or rename. Reading a name that is
never assigned anywhere is an error, and using a body's local from another
body is an error. Label parameter binds shadow a shared name within their
own body only; a param bind satisfies reads inside its own body (it binds a
frame slot), two bodies each binding the same name as a param is legal
(per-invocation slots), and reading another body's param from outside is the
cross-body error above.

**Label placement is order-independent (v16.2).** The program is its
top-level code; label bodies may be written before or between main-flow
statements. The parser hoists every top-level label body behind the main
flow before any analysis runs, so `pc 0` is always the main code, a label's
`ret` can never absorb following main code as its return operand, and a
top-level assignment anywhere in the main flow declares a shared variable.
A body runs from its `name:` (plus preceding `pub`/`export`/`@Type` markers)
to its first `ret` at anonymous-function depth 0, plus that `ret`'s operand
tokens on the same line — keep a `ret` and its expression on one line, and
start main-flow statements on a new line after a label's `ret`. A program
with no top-level code anywhere still enters at its first label, and the
canonical layout (main first, labels after) compiles byte-identically to
before.

## Label parameters

A label definition declares input bindings in its definition; callers supply
arguments before invoking the label. This makes labels user-defined ops with
the same postfix calling convention as built-ins: arguments first, then the
operation.

```
3 4 'add2             ; 7 — the call form
add2: a! b!
  ret a b add
```

Parameter bindings are the pass-through assignment tokens, written contiguously
after the label's colon:

- `name!` — bind one cell to local `name`.
- `_!` — bind and discard one cell.

The first binding receives the first value the caller supplied, the second the
second, and so on. Bindings must be contiguous at the start of the definition;
the first non-binding token ends the parameter list.

- **Arity** = the number of declared bindings. Labels with no bindings have
  arity 0 — all caller cells are discarded on entry.
- **Strict binding**: too few arguments at an invoke site → **compile error** when the
  stack depth is statically known (`label 'x' declares N parameter(s) but the call site
  leaves only M value(s)`), and a descriptive runtime error otherwise. Body entry
  depths are computed from actual invoke sites — call sites and structured-op
  callback sites alike, independent of label definition order; dynamic regions are
  poisoned conservatively and fall back to a runtime check that dies naming the
  label, parameter, and declared arity. Structured-op callbacks receive the same
  static check: a body that declares more bindings than the callback provides is a
  compile error (message: … but the `filter` callback provides only M value(s)…), covering
  `body for`'s index, `filter`/`any`/`all`/`array_map`'s element,
  `array_reduce`/`file_fold_lines`/`file_split_lines`/`range_reduce`'s accumulator
  pair, `bfs`/`dfs`/`find_first`'s node, `try`'s continuation, and `spawn`'s fresh
  frame (0 cells). Excess cells are
  silently discarded after the bindings are satisfied.
- Structured ops pass values implicitly: `5 body for` provides the loop index,
  and a `body: i!` binding consumes it.

```
5 body for              ; body is a bare fn reference
body: i!
  i print
  ret
```

**Fn cells (v16)** — a bare label name in expression position is its
callable: it evaluates to a **fn cell** (tag 22) carrying the label's code address,
declared arity, and name. `body`, `sq`, `worker` are values like any other —
store them, pass them through vars, hand them to any callback-taking op. The
consumer ops above (and `if`/`while`/`for`/`try`/`spawn`/…) accept a fn cell
from the stack; when the parser can see the label statically (the common
`5 body for` shape) the callback is inlined exactly as before, and the static
arity checks above apply. When a fn cell arrives dynamically (out of a var or
container), the runtime enforces the same contract: providing fewer values
than the label declares dies at the site naming the label. `print` renders a
fn cell as `<fn name/arity>`; `type_of` reports tag 22.

**One name, one meaning** — a name that is a label may not also be a
variable: assigning to a label name (including a shared declaration) is a
compile error (`name collision: 'x' is both a label and a variable — rename
one`). Label *parameter* binds are exempt where they must be: a weave task's
input binds name the tasks whose results it consumes (`task c: a! b!` with
tasks `a` and `b`), so a param bind may shadow a same-named label inside its
own body.

### Anonymous functions (`:` and `':`)

`:` is a label definition without a name — the fn-cell form of an inline
function. The body is the tokens that follow, through a **load-bearing
`ret`** that closes the body and must sit on the **same line**; the value
the body leaves on the stack is its result (the closing `ret` is bare —
write the body so the result is on top). Leading param binds are legal,
exactly like a named label's:

```nmerkar
xs : 2 mul ret array_map           ; callback fn cell, adjacent -> inlined
xs : x! x x mul ret array_map      ; binds when a name earns its tokens
0 n!
3 : n 3 lt ret : n 1 add n! ret while   ; two anon bodies, shared frame
: 42 ret spawn ch!
: x! x x mul ret sq!               ; store it — a fn cell like any other
```

`':` is the same definition followed by an immediate **apply**: the list
supplied below it is the argument vector — `apply` spreads its elements as
the stack and calls the body (declared arity is enforced at runtime by the
fn cell, same as any dynamic callback):

```nmerkar
[3 4] ': add ret print             ; 7
[3 4] ': a! b! a b add ret print   ; 7, named
```

**`'x` on a variable (dynamic call).** `'x` applies whatever the name
means: a label resolves to the static call; a **variable** holding a fn
cell lowers to `[load x, call]` — the `call` op (📞, `args… fn → r`) takes
the cell and invokes it with **its own declared arity** taking the stack
below (the consumer-style convention — no list packing). `call` also
applies a computed cell directly (`7 d "op" get call`). The one-name rule
makes the resolution unambiguous; a var holding a non-fn dies with
`expected a fn`; a short stack dies at the site naming the label, and
`try` contains both.

```nmerkar
addf f!
3 4 'f                          ; 7 — no [3 4] list
: x! x 1 add ret bump!
10 'bump 'bump 'bump            ; 13 — threads without list churn
```

Lowering: `:` collects the body and yields the fn cell at the definition site
(`PushAddr` of an unspellable `__qN` label), and hoists the body's
instructions after the main flow — so a callback consumer written right
after stays **adjacent** to the fn reference and keeps the inline fast
path, the static arity check, and continuation frame-sharing for
`while`/`for`/`if` bodies. `':` appends one `apply` op (`list fn → r`,
opcode 41 — slot retired with ADDR, revived here). Restrictions: the body
may not contain a label definition or a nested line break (an inner `:`/`':`
is legal and nests by `ret`-matching); a stored quote applies later through
`apply` on any fn cell (`[7] sqf apply`).

Dense: `:` is 🔖 (a v-run + 🏷 is a named definition, so the anonymous
form has its own marker); `':` is the CALL glyph + 🔖.

## Return values and stack draining

Every code path through a label body must end with `ret` — falling off the end
of a label is a compile error. Bodies that end in `break`/`continue` (loop-exit
continuations) or `if_else` (which transfers control to one of two bodies) are
exempt.

`ret` takes the expression that follows it as its operand:

- `ret expr` — return the single value the operand expression leaves.
- `ret a b c` — the operand nets three values; they are combined into a list
  and that list is returned. The caller destructures it with a `#` bind run:
  `"cmd" 'run_cmd out# err# code#`.
- Bare `ret` — return `null`; if the body produced values onto the real
  stack (a value sits above the frame base), that top cell is returned instead.

```
add2: a! b!
  ret a b add

run_cmd: c!
  c shell out! err! code!
  ret out err code
```

On return, the callee's **entire data stack is drained** back to the caller's
saved pointer and only the single return value remains. The caller's
stack pointer is saved just below the arguments at every call boundary —
`'label` calls, structured-op callbacks, weave tasks, `spawn` bodies, `try`/`retry`
bodies, and `filter`/`array_reduce`/etc. callbacks. Callees can therefore never
leak transient values into the caller's stack.

```
0 'foo
add             ; 0 + 0 -> 0, not 0 + 42
foo:
  42            ; produced but never named in ret
  ret 0         ; caller sees only 0; the 42 is drained
```

Recursion uses the same call stack as structured control flow; a label calls
itself the same way it calls any other label.

## Destructuring (`#`)

`name#` is an explicit destructure bind. A run of consecutive `#` tokens
peeks the structure on top of the hidden stack, binds its parts, and leaves
the structure itself on the stack:

- `x#` — **positional**: binds the next unfetched slot (a per-run counter
  advances on each keyless bind, `_#` included).
- `x#key` — **keyed**: binds the dict key / obj field `key` through the
  uniform container protocol (`get`). The key is an identifier, attached
  directly after the `#`, written the same way (ASCII) in both encodings —
  like the literal brackets.
- `_#` — discards one positional slot.

Semantics:

- **The structure stays on the stack**; each bind consumes only the value it
  fetched. The run is depth-neutral: `[1 2 3] a# b# _#` leaves the list
  itself on the stack with `a`=1, `b`=2. Consume it with `consume` when the
  structure is not wanted.
- **Every bind must resolve**: destructuring a non-container, an
  out-of-bounds slot, or a missing dict key / obj field dies at the source
  site. Nothing 0-fills or silently misses.
- **`!` never destructures** (v15.1; the v12 adjacency heuristic — bind runs
  after `shell`/`try`/`retry`/`regex_match`/`scan`/`next`/`'label` calls reaching
  inside — is removed). A bind after any op is a plain pass-through store of
  the whole value; bind the parts you want with `#`.
- Positional and keyed binds may mix in one run; keyed binds do not advance
  the positional counter.
- Numeric slot selection (`x#2`) and quoted keys are not supported — use
  `get`.

```
"cmd" 'run_cmd out# err# code#   ; multi-value ret: [out, err, code]
d a#bob b#jim c#tom                    ; dict fields (obj fields equally); d stays
it next v# m#                          ; iterator step: [value, more]
```

## Shared variables

A **shared** variable is declared by a plain-name
assignment in a TU's straight-line top level — the code before the TU's first
label definition:

```
0 count!                     ; declares shared `count`, initializes to 0
main:
  4 spawn-workers
  ...
worker: n!
  25000 loop body while
  ret
loop: n count lt ret
body:
  count++                    ; atomic add — see below
  n 1 add n!
  ret
```

- **Plain names everywhere.** Inside label bodies, a name declared shared at
  top level resolves to the shared variable; writes and reads are the usual
  `name!` / `name` tokens.
- **Declaration site.** In multi-TU/directory mode, *each* TU's own top-level
  prefix declares shared vars (an `init` TU publishes cross-thread state this
  way). Duplicate declarations across TUs of the same name are fine (one var).
- **Atomicity.** Each shared variable is a C11 `_Atomic` seqlock cell
  (`<stdatomic.h>` only — portable to any conforming C11 toolchain). Reads are
  snapshot reads (retry on writer-in-flight or torn sequence); `x++` and
  `x += k` compile to a single atomic read-modify-write, so racing increments
  from multiple threads serialize with **no lost updates** — `n` threads doing
  `x++` `k` times each yield exactly `n*k`.
- **Stores pass through.** A shared store (`count!`) leaves its value on the
  hidden stack exactly like a local store (v15.1 — the v14/v15
  shared-stores-consume asymmetry is removed; one token, one stack effect,
  in every scope).
- **Spawn transparency.** Spawned bodies get a fresh frame; shared vars are the
  way to publish results or counters across threads. They are GC roots and are
  scanned by the collector.
- **Scope errors.** A plain name assigned in more than one label body is a
  compile error (the bodies are distinct frames — the writes would not alias);
  reading a never-assigned name, or using another body's local, is an error.
  The fix in both cases: declare the name shared at the top level, or rename.
  Uruk `show` bindings are the exception: they are component-local public
  names, so different handlers may reuse one while retaining independent
  frames. Cross-body reads are still checked.

## Type glyphs

U+13110..U+13117 = int(0) float(1) ptr(2) byte(3) void(4) handle(5→2)
str(6→2) bool(7→21) — handle/str are ptr aliases; bool is a distinct scalar type; void is 4
(SIZEOF void = 8, not useful).

- After `LIT`: the type id is the value.
- Directly after the type-taking immediates (`_array`/`_tensor`/`_obj`/`_cast`/
  `_size_of` in text, the corresponding glyphs in dense): type **immediate** —
  the id is the value with no LIT. The id lands on top of any preceding length, so
  ARR/TENSOR consume `[len, type]` with type on top.
- Elsewhere a bare type glyph evaluates to its id (expression position).
- ASCII type keywords (`int float ptr handle byte bool`) work in all the same
  positions; a bare type keyword evaluates to its type id in text mode
  (mirroring the bare type glyph in dense). `str` is not a bare keyword —
  `_str` is the immediate string op — and `void` has no text keyword
  form.
- `array`/`tensor` are also plain ops taking `[len_or_list, type]` from the
  stack (see the opcode reference).

## Type tags

0 int, 1 float, 2 ptr, 3 byte, 4 void, 5 arr, 6 tensor, 7 list, 8 dict,
9 str, 10 chan, 11 atom, 12 buf, 13 obj, 14 bitmap, 15 time, 16 dur,
17 bloom, 18 iter, 19 set, 20 matrix, 21 bool, 22 fn. JSON null is
a null pointer (tag 2, payload 0). Booleans are distinct from integers and
bytes. `true` and `false` are literals in text mode; the bool type glyph
and `bool` keyword evaluate to type id 21. Dense emission encodes a boolean literal
as an integer followed by `_cast bool`.

## Runtime cell

`typedef struct { int tag; int64_t i; } Cell;` (16 bytes with alignment).
FLOAT stores the double **bit pattern** in `i`; `uf_f()` converts tag-aware.
Pointer payloads live in `i` (cast at use sites). Tagged objects (arr/tensor/
list/dict/str/chan/atom/buf/obj/bitmap/bloom) have a `{tag, len, esz}` header
preceded by a GC header. Execution state (data stack, call stack, locals) lives
in a `Ctx` so weave tasks and spawned threads each get a fresh one.

## Methods (@Type + dispatch)

Data owns processes: a method binds a label to a **type**, and any value
of that type can invoke it. The method's label lives in the type's
namespace, so the same method name can exist on any number of types, and
method code is reachable only through dispatch.

**Declaration** — `@Type` marks the next label def (dense: 🔧TypeName;
the type name is ASCII in both encodings):

```nmerkar
@Point area: self!                  ; struct method — key = struct id
  ret self "x" get self "y" get mul
@list area: self!                   ; built-in tag method — key = tag
  ret self length 100 mul
@int twice: self!                   ; scalars dispatch on their cell tag
  ret self 2 mul
```

- The type is a struct name or a type keyword (`list`, `dict`, `str`,
  `int`, … — any tag `type_of` reports). Unknown type = compile error.
- The label mangles to `Type.name` internally: dots cannot appear in
  identifiers, so methods never collide with ordinary labels, and the
  name is unspellable in source — **methods are dispatch-only** (only the
  dotted call form reaches them). One implementation per `(type, name)`; duplicates
  are compile errors. `pub` on a method is an error (dispatch-only).
- Methods are linkable across TUs by nature (dispatch goes through a
  global `(type key, selector)` table, not name resolution), and any TU
  or package can extend a type it does not own — including built-in tags:
  linking a package that defines `@list` methods extends every list.

**Built-in `Weave` methods (v16)** — `weave ... save w!` ends a block
and yields a **Weave value**: a `Weave` struct instance (built in; never
declare `struct Weave`) whose `tasks` field is `{name -> [fn, inputs,
count]}`. Every block-level label in a weave block is a task — the `task`
keyword is gone (retired slot 82). A task is a DAG **node** iff every
leading bind names a sibling task (zero binds = source node); any other
bind makes it a **function task** — a plain callable label, never
scheduled. Tasks are spelled `name:` (leading binds = inputs),
`4 name:` for fanout, inside `weave ... run|save`.

**Nesting** — a saved weave value is an ordinary shared value, so
weaves nest by reference: `save inner!`, then any task body in another
weave reads `inner`, edits it (`'inner.add`), and runs it
(`'inner.run`); results flow back as values (gate: t31_nestweave.n).
Literal nested `weave` blocks *inside* a task body are not yet
supported — hoist the inner block to a `save` and reference the value.

The Weave value is editable: `'w.check` validates (dies naming the
missing input or cycle) and returns the dependency order; `'w.run`
executes in dependency order (fanout count > 1 spreads the single
input's list — fn per element, results as a list) and returns the results
dict; `"name" 'w.del` removes a task;
`{"name" n "fn" f "in" [...] "count" c} 'w.add` appends one (consume
the returned receiver — method calls leave it on the stack). The
receiver rides inside the dotted quote — write `'w.run`, not `w 'w.run`.
Direct dict ops also work (`w "tasks" get`). Static `weave ... run`
keeps compile-time fusion and GPU lowering; the dynamic value schedules
on threads.

**Call** — the dotted quote is self-applying (v16 retired the `send` op; the parser lowers `'recv.method` to receiver + selector + dispatch):

```nmerkar
'p.area print                      ; the method call — one token
2 'p.scale q!                      ; extra args ride below the receiver
'l2.area print                     ; same selector, list type
```

- `'recv.method` is the method call: the receiver load + selector +
  dispatch, self-applying. The
  bare `'name` stack-selector form was removed — a selector without a
  named receiver has no dispatch.
- The receiver binds the **first** declared parameter — the Python-`self`
  position (convention: spell it `self!`); it arrives automatically from the
  receiver named in the dotted quote. Extra arguments bind the remaining
  parameters in caller order below it (`scale: self! f!` with `2 'p.scale`
  gives self=receiver, f=2). A method's arity is its declared parameter
  count.
- A miss dies at the source site naming the method (when any
  implementation exists anywhere) and the receiver's type key. There is
  no static call form — the value always decides.
- Dense: `'recv.method` is the addr glyph + ASCII `recv.method` (the
  struct-immediate spelling).

### Built-in methods (the v16 migration campaign)

78 type-targeting built-in ops are **automatic methods**: their selectors
exist in the dispatch table, callable via `'recv.method`. The bare
token stays the direct op call (the built-in / "super" form) — identical
code to before, and an override's body can call it to reach the built-in
behavior. User `@Type` entries with the same `(type key, selector)` take
precedence over the built-in for that type.

| tranche | selectors |
|---|---|
| container protocol | `get` `set` `get_or_zero` `contains` `keys` `remove` `length` `type_of` |
| strings | `split` `join` `slice` `find` `replace_all` `trim` `uppercase` `lowercase` `starts_with` `ends_with` `regex_match` `regex_replace` `regex_split` `glob_match` `parse_int` `parse_float` |
| sequences & vectors | `append` `pop` `sort` `filter` `any` `all` `unique` `flatten` `chunk` `group_by` `aggregate` `array_map` `array_reduce` `array_max` `array_min` `array_argsort` `array_search_sorted` `array_gather` `array_where` `array_get` `array_set` `scalar_eq` `scalar_lt` `scalar_gt` `scalar_gte` `scalar_lte` `bitmap_and` `bitmap_or` `bitmap_not` `bitmap_count` `add_to` `top_n` `sort_keys` `copy` `sum` `mean` `min` `max` `to_json` `parse_json` |
| structured handles | `enqueue` `dequeue` `close` `atomic_get` `atomic_set` `atomic_add` `cas` `bloom_add` `bloom_test` `next` `collect` `iter_map` `iter_filter` `transpose` |

A migrated op registers on every key that currently accepts it (universal
coercion preserved: `'s.sum` on a string coerces, same as bare
`sum`). Defining `@list length` overrides the built-in for list
receivers; other types still get the built-in.

Label names may share op mnemonics — method labels mangle to `Type.name`
in the parser (no collision with ordinary labels or ops).

Gate: `comp/tests/t25_methods.n` and `comp/tests/t26_migrated.n`.

### Helper methods (v16.1) — dispatch-only, no bare ops

Five selectors exist only in the dispatch table (implemented in both
runtimes; there is no bare token and no opcode slot). A user `@Type` with
the same `(type, selector)` overrides them per type.

| selector | receiver | stack | behavior |
|---|---|---|---|
| `partition` | list / arr / tensor | `n 'l.partition` | exactly n balanced groups (first `len%n` get one extra; trailing groups may be empty); n<1 dies |
| `pairs` | dict | `'d.pairs` | `[[k v] …]` in key order |
| `dict` | list | `'ps.dict` | pairs → dict; each element must be a `[k v]` pair (dies otherwise) |
| `compact` | list | `'l.compact` | new list without nulls — `0`, `""`, `false` are kept |
| `merge` | dict | `d2 'd1.merge` | d1 gains d2's entries (d2 wins), **in place**, receiver returned |

`pairs`/`dict` round-trip a dict through per-pair mapping; `partition`
splits work into a known number of groups; `compact` drops only optional
absence. Gate: `comp/tests/t35_helpermeth.n`.

## Struct fields

`struct Name { field:type, … }` declares a record layout (OBJ). Obj fields
are stored as full 16-byte Cells (`{tag, i}`), so every field is laid out at a
16-byte stride: consecutive scalar fields sit at offsets 0, 16, 32, … and a
struct's total size is `16 × field-count` (16 bytes minimum). `_size_of`
reports the total size and `_offset Struct.field` the field offset; both
reflect the 16-byte stride. Nested struct fields occupy the nested type's
total size (still a multiple of 16). Field access by name or offset goes
through the container protocol (`get`/`set`/`get_or_zero` with a string or int
key).

## Uniform container protocol

Six ops cover all element access, dispatched on the handle's tag:

| op | dict | list/arr/tensor | str | obj |
|----|------|-----------------|-----|-----|
| `get` | value (missing: dies) | elem at idx (OOB: dies) | byte at idx | field by name or offset |
| `get_or_zero` | 0 on miss | 0 on OOB | 0 on OOB | 0 on missing field |
| `set` | put | idx set (OOB: dies) | byte set | field set |
| `remove` | remove key (tombstone) | — | — | — |
| `contains` | key present | idx in bounds | substring found | field exists |
| `keys` | keys | — | — | field names |

`length` and `type_of` complete the protocol. A null (0) handle returns 0 from
`get_or_zero`/`contains`, dies elsewhere.

## Reference semantics

A container handle is a reference to the object, not a copy. Every mutation op
— `append`, `pop`, `set`, `remove`, channel `enqueue`/`dequeue`/`close`, atom
ops — acts in place on the object, and every name bound to the same handle
observes the change. Growth never re-allocates: `append` returns the same handle
it consumed (re-storing the result is never needed, and chaining or dropping it
is equally valid). `copy` (op 26) is the explicit deep copy. Mutation is not
synchronized across threads: for cross-thread state use chans, atoms, or shared
vars, not concurrent mutation of one list/dict.

## Container literals

Compile-time literals exist for lists, dicts, and typed arrays/tensors. The
brackets are ASCII `[` `]` `{` `}` in **both** encodings — ASCII is guaranteed
single-token for the Qwen tokenizer.

- `[ expr … ]` — **list literal**. Each element expression is evaluated on the
  hidden stack and must net exactly one cell; the closing bracket consumes the
  cells and leaves one list handle.
- `{ key val … }` — **dict literal** from alternating key/value expressions.
  The element count must be even; an odd count is a compile error.
- `[ expr … ] type array` / `[ expr … ] type tensor` — **typed array/tensor
  literal**: the list is built, then `array`/`tensor` copies its elements into
  a typed array of the given element type.

```
[1 2 3] l!                        ; list
{ "a" 1 "b" 2 } d!                ; dict
[0 1 2] int array nums!           ; int array
[1.0 2.0 3.0] float tensor t!     ; float tensor
[] e!                             ; empty list
[x y z] triplet!               ; elements may be arbitrary expressions
```

Multi-value returns inside a literal are not automatically destructured; use a
destructuring bind on the previous line if needed.

`array` and `tensor` are polymorphic:

- `len type array` — allocate an empty typed array of `len`
  elements.
- `list type array` — allocate a typed array and copy the
  elements of `list` into it.

The same applies to `tensor`. Elements are coerced to the element type
(int/float/byte) on copy.

## Opcode reference

222 slots (0..221); **199 live opcodes**. Every live opcode has a unique
dense glyph; the text mnemonics are the
full-word/`snake_case` names listed below. Glyph assignments are 1:1 and
final in `comp/src/lex.rs`. Retired slots are not listed. (Slot 83, retired
in place as `ENDT` since v10, is revived as `consume` in
v15.1 — text-only until v16.2 gave it 🍴. Slot 1, retired as `dup` since
v12, is revived as `walk` in v16.2, glyphed 🐾; `cap` 🔑 and `caps` 📋
were the last text-only holdouts, glyphed in v16.2.)

### Core stack, memory, and I/O

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 0 | 🌀 | `_lit` | → v | immediate follows (number/type glyph/keyword) |
| 6 | 🚂 | `add` | a b → a+b | |
| 7 | 🤐 | `sub` | a b → a−b | |
| 8 | 🌂 | `mul` | a b → a*b | |
| 9 | 😂 | `and` | a b → a&b | |
| 10 | 🚃 | `shr` | a b → logical a>>b | ints only; b<0 or b≥64: dies |
| 11 | 🤑 | `inc` | a → a+1 | |
| 12 | 🌃 | `dec` | a → a−1 | |
| 13 | 🪔 | `pow` | a b → a^b | C/Python pow; coerces, returns float |
| 14 | 🪑 | `sqrt` | a → √a | coerces, returns float |
| 15 | 🪒 | `lte` | a b → 0/1 | a≤b; coerces both sides to Number, NaN → 0 |
| 16 | 😃 | `for` | count\|coll body → | count: the body receives the index k; list/array/tensor: the body receives each element (length captured at entry; dicts die) |
| 17 | 🚄 | `'` | `'label` | call subroutine; the `_call` spelling was removed in v16 |
| 18 | 🤒 | `ret` | → | explicit return, operand expression (see Return values) |
| 19 | 🌄 | `_obj` | → h | type immediate (struct id) |
| 20 | 😄 | `get` | h k → v | polymorphic (protocol above) |
| 21 | 🚅 | `set` | h k v → v | polymorphic; returns stored value (pass-through) |
| 22 | 🪐 | `gte` | a b → 0/1 | a≥b; coerces both sides to Number, NaN → 0 |
| 23 | 🤓 | `array` | len_or_list type → h | polymorphic: top is a length or a list to copy; `_array <type>` immediate form; 64-aligned typed array |
| 24 | 🪫 | `shutdown` | → | graceful weave shutdown: sets the drain flag (see Concurrency) |
| 26 | 🌅 | `copy` | h → h' | deep copy |
| 27 | 😅 | `_cast` | v type → v' | static cast (immediate type): int/float/ptr/byte/bool, struct id = checked downcast; dies on mismatch |
| 28 | 🚆 | `macro` | (directive) | `macro name { body }` |
| 29 | 🤔 | `tensor` | len_or_list type → h | as `array`; 64-aligned |
| 33 | 🌆 | `setv` | value → value | `<v>!` store, local or shared (pass-through, v15.1) |
| 34 | 😆 | `getv` | → value | bare `name` — local / shared read (snapshot for shared); v15 removed the `@` suffix spelling |
| 35 | 🚇 | `_str` | → h | bare `"…"` preferred |
| 36 | 🤕 | `concat` | a b → h | tag-dispatched: str/arr/list concat |
| 37 | 🌇 | `format` | args… fmt → h | pops 1 + the fmt string's directive count (`%%` none, `*` one more); more than 16 directives dies before any pop |
| 38 | 😇 | `buffer` | size → ptr | raw (untracked) buffer |
| 40 | 🚉 | `copy_memory` | dst src n → | |
| 41 | 🤖 | `apply` | list fn → r | spread the list as args and call the fn cell (the `':` form) |
| 42 | 🌈 | `load` | addr → value | raw memory read; a string operand reads its first byte (unsigned) |
| 43 | 😈 | `store` | value addr → | raw memory write |
| 44 | 🚊 | `_size_of` | type → n | |
| 45 | 🤗 | `_offset` | → n | compile-time `Struct.field` |
| 46 | 🌉 | `struct` | (directive) | `struct Name { field:type, … }` |
| 47 | 😉 | `malloc` | size → ptr | raw (untracked) |
| 48 | 🚌 | `free` | ptr → | raw only — never on GC handles |
| 49 | 🤘 | `_syscall` | args… num → ret | syscall by number |
| 50 | 🌊 | `gc` | → | requests a full mark-sweep collection (deferred while workers run) |
| 51 | 😊 | `import` | (directive) | `import c"fn"(types)->ret` |
| 52 | 🚍 | `export` | (directive) | `export "name"` before a label |
| 53 | 🤙 | `extern` | → address | `extern "symbol"` — global C symbol via `__asm__` |
| 54 | 🌋 | `print` | v → | type-aware recursive representation; top-level strings print raw |
| 55 | 😋 | `scan` | fmt → list | fscanf semantics; list holds values followed by count |
| 83 | 🍴 | `consume` | v → | consume the top value (the v15.1 companion to pass-through stores) |
| 206 | 🛎 | `entry` | → | marks program entry; implicit jump from pc 0 |

### Containers

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 56 | 🚐 | `dict` | → h | open-addressing hash map (FNV-1a) |
| 57 | 🧶 | `save` | end weave..save | produce the Weave value (see "Weave") |
| 58 | 🧷 | `weave_run` | tasks-dict → results-dict | execute a weave value's DAG in dependency order |
| 59 | 🧸 | `weave_check` | tasks-dict → order | validate a weave value's DAG, return the schedule |
| 62 | 🤚 | `list` | → h | growable cell vector |
| 63 | 🌌 | `append` | h v → h | appends in place; returns the same handle (reference semantics) |
| 64 | 😌 | `pop` | h → v | empty: dies |
| 65 | 🚑 | `channel` | cap → h | bounded MPSC ring (blocking) |
| 66 | 🤛 | `enqueue` | h v → | blocks while full; dies on closed chan |
| 67 | 🌍 | `dequeue` | h → v | blocks while empty; closed+empty → 0 |
| 68 | 😍 | `close` | h → | |
| 69 | 🚒 | `atomic` | v → h | atomic i64 cell |
| 70 | 🤜 | `atomic_get` | h → v | atomic load |
| 71 | 🌎 | `atomic_set` | h v → | atomic store |
| 72 | 😎 | `atomic_add` | h n → old | atomic fetch-add |
| 73 | 🚓 | `cas` | h old new → 0/1 | compare-and-swap |
| 74 | 🤝 | `type_of` | h → tag | tag numbering |
| 75 | 🌏 | `length` | h → n | generalized (arr/tensor/list/dict/chan/bitmap/str) |
| 119 | 🌜 | `get_or_zero` | h k → v_or_0 | never dies on absence |
| 120 | 😙 | `contains` | h k → 0/1 | membership |
| 121 | 🚣 | `orelse` | a b → c | a if truthy else b |
| 122 | 🤨 | `keys` | h → list | dict keys / obj field names |
| 152 | 🌦 | `remove` | h k → | dict: tombstone |

### Arithmetic & logic

int ops die on float/pointer operands (use CAST, `cast`, or `uf_f`-aware ops). `pow`,
`sqrt`, `lte`, `gte` (indices 13–15, 22) live in the core table above; they
coerce their operands via the universal coercion rules.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 104 | 😕 | `div` | a b → a/b | int truncates toward zero; float f64. b=0: dies |
| 105 | 🚚 | `rem` | a b → a%b | C remainder (sign follows dividend). b=0: dies |
| 106 | 🤤 | `eq` | a b → 0/1 | loose equality (==); coerces per universal coercion rules |
| 212 | 🥙 | `structural_equal` | a b → 0/1 | strict equality (===); types and values must match |
| 213 | 🥚 | `structural_not_equal` | a b → 0/1 | strict inequality (!==) |
| 107 | 🌙 | `lt` | a b → 0/1 | numeric or string lexicographic |
| 108 | 😖 | `gt` | a b → 0/1 | as lt |
| 109 | 🚛 | `not` | a → 0/1 | 1 if a==0 |
| 110 | 🤥 | `or` | a b → a\|b | ints only |
| 111 | 🌚 | `xor` | a b → a^b | ints only |
| 112 | 😗 | `shl` | a b → a<<b | ints only; b<0 or b≥64: dies |
| 113 | 🚜 | `bnot` | a → ~a | ints only |

### Structured control flow

Compiler-resolved; bodies are fn references (bare label names, `'label` is
the call form — and anonymous `: … ret` bodies). `break`/`continue`
outside a loop are compile errors. **v16.1 polymorphic conditions**: `if`,
`if_else`, and `while` accept an ordinary value **or** a fn reference in the
cond slot. A value is tested once with truthiness; a fn cell is called
(arity 0) and its return tested — for `while`, per iteration. A value cond
on `while` cannot change: falsy never runs the body, truthy runs until
`break` (the `1 body while` forever idiom).

**v16.1 `for` over ordered collections** — the count slot takes an int
(index provided per iteration, as before), a numeric string or float (coerced
count), or a list / typed array / tensor (the **element** provided per
iteration; length captured at entry — growth inside the loop does not
extend the run). Dicts and bitmaps die: they are not ordered collections
(`d keys` + list-`for` covers dicts). Strings are counts, not char loops.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 114 | 🤦 | `if` | cond body → | body = fn; cond = value (truthiness) or fn (called, return tested) |
| 115 | 🌛 | `if_else` | cond then else → | branches = fn; cond as `if`; a body may end with it |
| 116 | 😘 | `while` | cond body → | body = fn; cond = fn (called per iteration, exit on falsy) or value (tested once; truthy = until break) |
| 117 | 🚢 | `break` | → | to end of nearest enclosing while/for |
| 118 | 🤧 | `continue` | → | next iteration of nearest enclosing loop |

### Sequences

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 123 | 🌝 | `range` | start stop → list | ints [start, stop) |
| 124 | 😚 | `sort` | seq → seq' | Timsort (stable); list and arr |
| 125 | 🚦 | `filter` | list fn → list' | keep elems where pred truthy |
| 126 | 🤩 | `any` | list fn → 0/1 | short-circuits; empty → 0 |
| 127 | 🌞 | `all` | list fn → 0/1 | short-circuits; empty → 1 |
| 164 | 🌩 | `group_by` | list fn → dict | fn (elem → key); dict maps key → list |
| 165 | 😤 | `aggregate` | dict fn → dict' | map each group's value-list through fn |
| 166 | 🚶 | `unique` | list → list' | dedup, first-occurrence order, O(n) via dict |
| 167 | 🤳 | `flatten` | list → list' | flatten one level |
| 168 | 🌪 | `chunk` | seq size → list | split into size-element pieces (last may be short); size<1: dies |

### Vector ops (136–154, plus 169–171, 185–186, 201, 214)

Operate on typed arrays of numeric element type; autovectorized C loops;
results freshly allocated. **Operand normalization (v15.1)**: a collection
operand is normalized to a typed array at the op boundary — a list becomes a
typed array (int elements stay int unless one forces float: float tag,
non-integral numeric form, or no numeric form, which coerces to NaN as in
scalar arithmetic), a bitmap becomes the int array of its set-bit indices,
and a scalar or string operand becomes a one-element array by the scalar
numeric-coercion table. An element with no numeric form (dict, obj, chan,
multi-element list, raw pointer) dies naming the index; a non-collection
operand without a numeric form dies. `array_get`/`array_set` are exempt —
they are the raw, validation-free accessors. Bitmap ops (`bitmap_and/or/
not/count`, and the mask slot of `array_gather`/`array_where`) coerce
list/arr/tensor operands to bitmaps via element truthiness. A **bitmap**
(tag 14) is a dense LSB-first u64-word array — the mask currency of the
`scalar_*`/`array_*` family.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 136 | 😝 | `array_max` | arr arr → arr' | elementwise max |
| 201 | 😭 | `array_min` | arr arr → arr' | elementwise min |
| 137 | 🚩 | `scalar_eq` | arr scalar → bitmap | |
| 138 | 🤬 | `scalar_lt` | arr scalar → bitmap | |
| 139 | 🌡 | `scalar_gt` | arr scalar → bitmap | |
| 140 | 😞 | `scalar_gte` | arr scalar → bitmap | |
| 141 | 🚪 | `scalar_lte` | arr scalar → bitmap | |
| 142 | 🤭 | `bitmap_and` | bm bm → bm' | |
| 143 | 🌤 | `bitmap_or` | bm bm → bm' | |
| 144 | 😟 | `bitmap_not` | bm → bm' | |
| 145 | 🚫 | `bitmap_count` | bm → n | popcount |
| 146 | 🤮 | `array_gather` | arr bm → arr' | keep set-bit elements |
| 147 | 🌥 | `sum` | arr → scalar | empty → 0 |
| 148 | 😠 | `mean` | arr → f64 | empty: dies |
| 149 | 🚬 | `min` | arr → scalar | empty: dies |
| 150 | 🤯 | `max` | arr → scalar | empty: dies |
| 153 | 😡 | `array_map` | arr fn → arr' | elementwise fn (elem → elem) |
| 154 | 🚲 | `array_reduce` | arr init fn → acc | generic reduction fn (acc elem → acc) |
| 169 | 😥 | `array_argsort` | arr → idx_arr | indices that would stably sort |
| 170 | 🚹 | `array_search_sorted` | sorted_arr val → idx | binary-search insertion point |
| 171 | 🤴 | `array_where` | arr arr bm → arr' | blend: bit set → first arr, else second |
| 185 | 😩 | `array_get` | h idx → v | direct typed array read, no handle validation |
| 186 | 🛀 | `array_set` | h idx v → | direct typed array write |
| 214 | 🔀 | `transpose` | mat → mat' | swaps rows/cols; dies on non-matrix |

`array_map`/`array_reduce` keep the family compact: unary math beyond the
core (e.g. libm `sin`, `ceil`) is `array_map` over an IMPORTed libm fn;
windowed/grouped/cumulative reductions are `array_reduce`.

### Time (scalar cells: time tag 15, dur tag 16, both i64 nanos)

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 155 | 🤰 | `now` | → t | CLOCK_REALTIME nanos |
| 156 | 🌧 | `parse_time` | str fmt → t | `"unix"` (float s) or strptime(3) |
| 157 | 😢 | `format_time` | t fmt → str | `"unix"` or strftime(3); honors process TZ |

Calendar arithmetic, durations, truncation, time-series joins are library code
(`mods/`).

### Bloom filter (tag 17; double-hashed FNV-1a, 1% FP at n)

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 158 | 🚴 | `bloom` | n → h | n<1: dies |
| 159 | 🤱 | `bloom_add` | h v → | ints by value, strings by content |
| 160 | 🌨 | `bloom_test` | h v → 0/1 | 1 = maybe, 0 = definitely not |

### Script I/O

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 161 | 😣 | `read_file` | path → str | whole file; not found: dies |
| 162 | 🚵 | `write_file` | path str → | create/truncate; error: dies |
| 163 | 🤲 | `argv` | → list | program argv as list of strings |
| 1 | 🐾 | `walk` | root pattern → list | recursive file listing: regular files whose basename matches the fnmatch pattern, full paths, sorted lexicographically; directories traversed but not returned, symlinked dirs not followed; capability `fs.read`, workspace-gated at the root (JS target walks the fs table) |

### Shell

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 85 | 🌑 | `shell` | cmd → list | returns `[out, err, status]`; -1 spawn failure, 128+signal. `cmd` is a string (`/bin/sh -c`) or a list of strings — the list form execs argv directly, no shell and no quoting (elements must be strings; empty list dies) |
| 86 | 🔑 | `cap` | "name" → 0/1 | query a capability; see "Capability discovery" |
| 87 | 📋 | `caps` | → dict | effective capability report; see "Capability discovery" |
| 88 | 😑 | `shell_stream` | cmd → chan | detached thread feeds stdout line-by-line (cap 64) |
| 89 | 🚖 | `execute` | list → status | no shell; list is argv (elem 0 = program) |

### Strings & regex

All results freshly allocated. Indices are **byte** indices. Embedded
backtracking regex engine (no dependencies).

Regex syntax: literals; `\` escape; `.` any char except EOS; `*` `+` `?` greedy
(with backtracking); `[...]` char classes (ranges, negation `[^...]`, `]`
first is literal); `^` start anchor, `$` end anchor; `|` alternation; `(...)`
capture groups (max 9, group 0 = whole match). Malformed pattern = runtime die.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 90 | 🤠 | `regex_match` | str pat → list | returns `[groups, found]`; first match; group strings 0..n |
| 91 | 🌓 | `regex_replace` | str pat repl → str' | replace ALL; `\1`..`\9` backrefs |
| 92 | 😒 | `regex_split` | str pat → list | pieces between matches; empty matches skipped |
| 93 | 🚗 | `glob_match` | str pat → 0/1 | fnmatch-style |
| 94 | 🤡 | `split` | str sep → list | literal separator; empty sep: dies; the source string is left intact |
| 95 | 🌔 | `join` | list sep → str | |
| 96 | 😓 | `slice` | seq a b → seq' | tag-dispatched (str/arr/list); Python slice semantics |
| 97 | 🚘 | `find` | str sub → idx | first occurrence, −1 on miss |
| 98 | 🤢 | `replace_all` | str old new → str' | literal replace all; empty old: dies |
| 99 | 🌕 | `trim` | str → str' | strips isspace both ends |
| 100 | 😔 | `uppercase` | str → str' | ASCII uppercase |
| 101 | 🚙 | `lowercase` | str → str' | ASCII lowercase |
| 102 | 🤣 | `starts_with` | str affix → 0/1 | |
| 103 | 🌘 | `ends_with` | str affix → 0/1 | |

### Large-data & graph ops

No file-handle object type; every op is self-contained.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 172 | 🌫 | `mmap` | path → str | read-only zero-copy string; GC-unmapped on sweep. All string ops work |
| 173 | 😦 | `file_each_line` | path fn → | call fn (line → flag) per line; stops early when fn returns 0 |
| 174 | 🚼 | `file_fold_lines` | path init fn → acc | streaming reduce; fn (acc line → acc) |
| 175 | 🤵 | `file_split_lines` | path sep init fn → acc | streaming split of a regular file or pipe/stdin (`/dev/stdin`); fields via `field_get`/`field_int`/`field_float`/`field_slice`/`field_byte` |
| 176 | 🌬 | `field_get` | field_idx → str | zero-copy field view (current file_split_lines line) |
| 177 | 😧 | `field_int` | field_idx → int | parse field directly, no alloc |
| 178 | 🚾 | `field_float` | field_idx → float | parse field directly, no alloc |
| 179 | 🤶 | `field_slice` | field_idx off len → str | zero-alloc field substring |
| 180 | 🌮 | `field_byte` | field_idx off → int | single byte from field, no alloc |
| 181 | 😨 | `file_match_lines` | path pat → chan | spawn producer streaming regex-matching lines (cap 64); closed at EOF |
| 182 | 🚿 | `bfs` | start fn → list | breadth-first visit-order; fn (node → neighbors) |
| 183 | 🤷 | `dfs` | start fn → list | depth-first pre-order; same fn contract |
| 184 | 🌯 | `find_first` | start fn pred → v_or_0 | BFS with early exit: first match or 0 |
| 187 | 🤸 | `add_to` | dict key amount → | dict[key] += amount; missing starts at 0 |
| 188 | 🌰 | `field_add_to` | dict field_idx amount → | dict[field] += amount; no Str alloc |
| 189 | 😪 | `field_inc` | dict field_idx → | dict[field] += 1; no Str alloc |

**Memory model of the streaming file ops** (172–175, 181): lines are read
incrementally (`getline`) and the file is never materialized whole — but
every line becomes a short-lived GC string, so peak RSS empirically grows
with input size (≈ input bytes on glibc; allocator retention, independent
of `--gc-threshold`). They are streaming in *line delivery* and *allocation
churn*, not constant-memory primitives; a fold that keeps only a small
accumulator still touches RSS ≈ input size on large files. Field views
(`field_get`/`field_slice`) are zero-copy into the current line.

### JSON

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 190 | 🛁 | `parse_json` | str → v | object → dict, array → list, number → int/float, true/false → tagged booleans (21), null → null pointer (2) |
| 191 | 🤹 | `to_json` | v → str | tagged booleans → `true`/`false`, null pointer → `null`; dict keys must be strings; atom/chan/iter/bitmap/bloom: dies |

JSON booleans are the same type as `true` and `false` literals. They participate
in loose numeric coercion (`true` → 1, `false` → 0), but retain tag 21 for
`type_of`, `structural_equal`, dict keys, and JSON round trips. `eq` is loose:
`true 1 eq` returns 1, while `true 1 structural_equal` returns 0. Bytes print
and serialize as numbers. A `bool array` or `bool tensor` stores one byte per
element and returns tagged booleans; numeric array arithmetic requires numeric
element types. C imports may declare `bool` arguments and results, mapped to
C `_Bool` and tagged Nmerkar booleans.

### Iterators (tag 18)

Single-use, mutable cursors. Every collection is iterable.

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 192 | 🌱 | `iter` | h → it | list/arr/tensor (elems), dict (keys), str (bytes), chan (until close), bitmap (set-bit indices) |
| 193 | 😫 | `next` | it → list | returns `[value, more]`; exhausted → `[0, 0]`; non-iter: dies |
| 194 | 🛋 | `collect` | it → list | drain into fresh list |
| 195 | 🤽 | `iter_map` | it fn → it' | lazy map; fn (v → v') |
| 196 | 🌲 | `iter_filter` | it pred → it' | lazy filter; pred (v → 0/1) |
| 197 | 😬 | `file_emit` | path it → n | stream any iterable to file, one item per line; returns count |

### Error containment & threads

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 198 | 🛌 | `try` | body → list | returns `[result, ok]`; success → `[value, 1]`, die → `[0, 0]` |
| 199 | 🤾 | `retry` | n body → list | same as `try`; try up to n+1 times |
| 200 | 🌳 | `spawn` | body → chan | detached thread; body must end with `ret`, whose value is enqueued + chan closed at body end; `dequeue` = join |

`die` unwinds to the nearest `setjmp` checkpoint set by `try`/`retry` (they
nest); with no checkpoint, `die` is fatal. No backoff, jitter, or exception
typing — count and containment are the whole policy.

### Conversion

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 202 | 🛍 | `parse_int` | str → int | strtoll base 10 |
| 203 | 🥀 | `parse_float` | str → float | strtod |
| 204 | 🌴 | `format_int` | int → str | |
| 205 | 😮 | `format_float` | float → str | |
| 217 | 🔁 | `cast` | v type → v' | dynamic cast — the explicit form of universal coercion; see "Casting" |

### Casting

Two casts, one per casting discipline:

- **`_cast` (27, immediate, prefix)** — **static**: a C-style conversion with
  no value-content interpretation. The type immediate is any
  static-castable type: `int`/`float`/`ptr`/`byte`/`bool` (raw scalar conversions —
  float truncates toward zero to int, int widens to float, ptr reinterprets
  its address as an integer and back, byte truncates to the low 8 bits,
  bool follows numeric truthiness and pointer non-nullness) or a
  struct name (checked downcast: compares the struct id, dies on mismatch).
  As prefix preprocessing, a literal operand folds at compile
  time (`2 _cast float` compiles to the constant `2.0`).
- **`cast` (217, postfix)** — **dynamic**: `[v type] → v'`, content-aware,
  the *explicit* form of universal coercion (and therefore always legal on
  `strict` values). Targets: `int` (universal numeric coercion — strings
  parsed, single-element lists unwrapped — then truncated; dies if the value
  has no numeric form), `float` (universal numeric coercion), `ptr` (raw
  reinterpret, as `_cast`), `byte` (truncate), `bool` (parse strings `"true"`
  and `"false"`; other values use truthiness), the str **tag** `9`
  (`_lit 9 cast` — universal string coercion, the rendered representation),
  and struct ids `≥1000` (checked downcast, identical semantics to
  `_cast Name`). Other type ids die.

```
"42" int cast            ; 42        (dynamic: parses the string)
"42" int cast loose 1 add ; 43       (cast results stay strict)
2 float cast 0.5 add      ; 2.5
42 _lit 9 cast            ; "42"      (universal string coercion)
p 1000 cast              ; checked downcast to struct id 0
2 _cast float             ; 2.0       (static, folded at compile time)
3.9 _cast int             ; 3         (static truncation, no parsing)
true 1 structural_equal  ; 0         (bool and int are different tags)
"false" bool cast         ; false     (content-aware string conversion)
```

`_cast` and `cast` coexist by design: the two have genuinely different
semantics (static `_cast int` on a string reinterprets the handle; dynamic
`int cast` parses the content), and only the immediate form resolves a
struct *name* to its compiler-assigned id at compile time.

### Script convenience (207–211), strictness (215–216)

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 207 | 🥛 | `has_args` | → 0/1 | 1 if `argv` has more than one element (equivalent to `argv length 1 gt`) |
| 208 | 🥜 | `arg_index` | idx → int | `argv[idx]` parsed as integer via `strtoll`; out of bounds: dies |
| 209 | 🥝 | `sort_keys` | dict → key_list | `keys` + `sort` fused; returns dict keys sorted ascending |
| 210 | 🥞 | `top_n` | dict n → list | top-n `[key value]` pairs by value descending, ties by key ascending; selection sort |
| 211 | 🥘 | `range_reduce` | count init fn → scalar | fold over range 0..count; fn `(acc i → acc)` called per iteration |
| 215 | 🔒 | `strict` | v → v | mark the value strict — no implicit coercion from then on (compile-time; see "Strictness") |
| 216 | 🔓 | `loose` | v → v | remove strictness from the value (compile-time) |

### Debugging ops (218–221)

| idx | | mn | stack | notes |
|----|---|----|----|-------|
| 218 | 🔍 | `dbg` | v → v | peek-print the stack top to **stderr**: `dbg <site>: <value>`; same smart rendering as `print`; the stack is not changed |
| 219 | 🎯 | `check` | v → — | one-token assert: consumes the condition; a falsy value dies `check failed` at that source site |
| 220 | 🕒 | `timer` | → int | monotonic clock in nanoseconds (int cell); only differences are meaningful — the base differs across targets and clocks |
| 221 | 📊 | `memstats` | → dict | GC stats `{gc, objs, live, alloc}`: collections run, live objects, live bytes, total bytes allocated (native GC; the JS target's heap is host-managed, so all four read 0 there) |

### Modules & directives

| idx | | mn | notes |
|----|---|----|-------|
| 78 | 😏 | `use` | `use [name] "source" [policy P] [allow caps] [deny caps]` — local mod (bare name) or package (schemed; see "Packages") |
| 79 | 🚔 | `mod` | `mod "name"` — translation-unit name |
| 80 | 🤞 | `pub` | export next label to global namespace |
| 81 | 🌐 | `weave` | begin task scope (block-level labels are tasks) |
| 84 | 🤟 | `run` | schedule the DAG, wait; optional terminal task name |

Task bodies end with an explicit `ret`.

## Reflection

`type_of h → tag`, `length h → n` (generalized), `keys h → list` (dict keys or
obj field names). OBJ objects carry a tag header (tag obj, struct id); field
access by name or offset goes through the container protocol. CAST is checked
(struct ids compare, mismatch dies); `cast` performs the same check
dynamically for struct ids ≥1000.

## Modules: USE and binding manifests

`use "name"` with a bare, scheme-less name: links `-l<name>` and loads the binding
manifest `<name>.ufm`,
searched in `./mods`, `~/.nk/mods`, then `$NKMODPATH` dirs. A manifest is a
Nmerkar file containing IMPORT/EXTERN/STRUCT lines; compiled as part of the
USEing TU. Ships: `m.ufm`, `c.ufm`, `pthread.ufm`, `curl.ufm`, `sdl2.ufm`,
`ssl.ufm`. `-lpthread -lm` always linked; additional `-l<name>` per USE.

### FFI details

- A bare name may also name an **extension** (`<name>.nkext`, SPEC
"Extensions"): `use` loads the extension when one exists, the manifest when
one exists, and both when both do.

### FFI details

- `import c"fn"(types)->ret` — declares an unprototyped C function; args cast
  at call site. Generated C aliases the symbol (`__asm__`), so libc names
  already prototyped by the prelude are safe to import. Varargs: declare fixed
  params then `...` (e.g. `import c"printf"(ptr,...)->int`); at the call site
  supply [fixed params..., varargs..., vararg-count] — the count of variadic
  arguments as the topmost int cell, e.g. `"x=%d" 7 1 'printf`. The
  runtime reads the count first, so it never scans for the format
  string (unrelated pointer cells deeper on the stack could otherwise be
  misread as the format). A missing/malformed count cell fails at runtime with
  `variadic call: top cell must be the vararg count`. `->int` is C `int`
  (32-bit), sign-extended into the 64-bit cell.
- `extern "symbol"` — yields the address of a global C symbol for use with
  `load`/`store`. Runtime exposes `nk_argc` and `nk_argv` this way (though
  `argv` op 163 is preferred).

## Extensions

An **extension** adds ops to the language without changing the compiler: one
file, `<name>.nkext`, declares each op and carries its implementations.
`use "name"` loads it under the same gate as any `use` (`ffi.use`, plus the
per-module allow/deny lists). The search path, in order: `extensions/`
walking up from the input file's directory, then `./extensions`, then
`~/.nk/extensions`, then each `$NKEXTPATH` directory — as
`<dir>/<name>.nkext` or `<dir>/<name>/<name>.nkext`. The compiler build that
runs in the browser loads none (it has no disk); `nk --emit-js` does.

A manifest is line-based, with `;` comments outside the fragments:

```
link <lib>                     ; repeatable: -l<lib> on the link line
op <name> <pops> <pushes> [flags] [usage "<text>"]
c{ <C fragment> }              ; or: c <file>   (path relative to the manifest)
js{ <JS fragment> }            ; or: js <file>
asset <name> <file>            ; embedded as the C string uf_ext_asset_<name>[]
```

An asset ships a data file — a browser script, a template — inside the
program: the compiler embeds its bytes as a C string literal at the top of
the extension's C fragment.

- `<pops>`/`<pushes>`: the fixed stack effect, or `?` for a number that is
  not fixed (the arity checker then treats the depth after the op as
  unknown).
- Flags: `cap=<capability>` (one of the eight, or `fs.mmap` for both file
  capabilities); `coercing` (the op converts its operands implicitly, so the
  strictness pass rejects a strict operand); `js=no` (no JS implementation
  even when the fragment defines one); `callback=<pops>:<slot>:<pushes>…`
  (the op invokes a quoted label: `pops` is its total operand count and each
  `<slot>:<pushes>` names an operand slot, 0 the topmost, and the values the
  label receives there — the arity checker then holds the label's declared
  parameters to what the op provides, as it does for `filter`, naming the op
  given by `callback-name=<word>`); `callback-op` (it invokes a quoted label
  with operand-derived values, which the strictness pass tracks);
  `push-source-name` (the op takes the name of the variable the preceding
  instruction stored or loaded as a string operand, pushed right before the
  op — the store passes its value through, so `text! show` and the load
  `body show` both hand the op the value and its name; anything else before
  the op is a compile error, since an anonymous expression has no name);
  `helper=<C identifier>` (use an explicit runtime helper instead of the
  default `op_<ext>_<name>`, allowing a compatibility alias to share an
  implementation and its compiler contract identity).
  `usage` takes the rest of the line in double quotes; `nk ext <name>`
  prints it.
- The C fragment is compiled into the program right after the runtime, in
  the same translation unit: it defines `static void op_<ext>_<name>(Ctx*cx)`
  for each op, or the explicit `helper=` identifier, and may use every runtime
  internal — cells, the stack, the collector, threads. The JS fragment is
  inlined inside the emitted runtime's closure and defines the corresponding
  `function <helper>(rt)` (it may be
  `async`), with the same reach into that runtime. An op with a JS
  implementation runs on both targets; one without is a codegen error on the
  JavaScript target (`op_<ext>_<name>: not supported by the JavaScript
  target`).
- A fragment runs to the brace that closes its `c{`/`js{` opener, however
  many functions it contains.
- Nothing is an object file and nothing is loaded at run time: the emitted C
  and JS stay self-contained and deterministic, and the compiled-program
  cache keys on the manifest text together with the contents of every
  fragment and asset the manifest loads from files (`c <file>`, `js <file>`,
  `asset`).

**Spelling.** A `use`d extension's ops are words of that file. The bare
`<name>` is first-come-first-served among the file's extensions, in `use`
order; every op is also spelled `<ext>.<name>`, and that path always reaches
the extension that declares it, whatever the bare winner. A core op's word
cannot be declared (the manifest is rejected). One name, one meaning: a
variable, parameter, destructuring bind or label that takes an extension
op's word in that file is a compile error. Both encodings write the same
ASCII word.

**Capabilities.** An extension op's `cap` is gated exactly like a core op's:
at compile time (the `sandbox:` diagnostic) and at run time through the
ceiling — the compiler emits the `uf_rt_cap` check at each call site, since
a fragment is not part of the runtime and cannot be relied on to gate
itself. An extension op without `cap` is always allowed.

**Trust.** A C fragment is native code compiled into the program: the
runtime mask cannot constrain what it does. Loading an extension is the
same trust as `use "curl"`. The sandbox bounds untrusted programs, not
untrusted extensions — a program reaches an extension's ops only through a
`use` it was granted.

**Running Nmerkar code from a fragment.** A label reference on the stack is
a fn cell (`T_FN`): `uf_fn(cell)` is its `{ addr, ar, nm }` record, and
`nk_spawn_frame(addr)` gives the label's frame size from the emitted table.
Push the arguments, then `uf_call_fn(ctx, cell, frame, -1, nargs)`: it
re-enters the interpreter for the call and returns when the label's `ret`
pops the frame it pushed, leaving the return value on the stack; it dies
when the label declares more parameters than the call provides.
`uf_try_once(ctx, cell, &out)` is the contained form for no arguments;
`uf_try_call(ctx, cell, frame, nargs, &out)` is the form a host uses for a
handler — arguments already pushed, the label's own frame — returning 1
and the result, or 0 after a `die`, whose text is then `uf_die_last()` on
that thread, with the stacks and frame restored. A fresh context is
`ctx_new(dcap, ccap)` (the spawn ops use `1<<16, 1<<12`), freed with
`ctx_free`. A thread that runs code counts as a collector worker:
`uf_gc_worker_enter()` before `pthread_create`, `uf_gc_worker_leave()`
before the worker returns. Channels are `Ring*` (`uf_ring_new(cap)`,
`ring_enq`, `ring_deq1`, `ring_close`). Handles are collector-managed:
keep them on a context stack, or under `UF_PROTECT(&ptr)` …
`UF_UNPROTECT()`. The JS runtime's forms are `preludeCall(rt, fn, nargs)`
and `tryOnce(rt, body, sp0)`, both awaited. The fixture extension
(`comp/tests/exts/fixture`) exercises each of these.

A contained call owns the protect stack it opens: an op that dies between
its `UF_PROTECT` and its `UF_UNPROTECT` leaves no slot behind — the next
collection would read a frame that is gone. `uf_tr_depth()` is the thread's
current depth; both contained forms unwind to the depth they began with.

**Running host code contained.** `uf_try_host(ctx, fn, arg)` runs a function
of the fragment's own — `fn(arg)` may call runtime ops and may `die` — and
returns 1 when it returned or 0 after a `die`, whose text is then
`uf_die_last()`. `ctx` is the thread's context when the function works on
one, else `0`; either way the stacks and the protect stack are as the call
found them, so a result leaves the function through `arg`, never the data
stack. It is the form for a host's runtime work between handlers — parsing
a request body, encoding a response — where a `die` outside any handler
would otherwise end the process. The fixture's `hostdie` exercises both
paths.

`nk ext` lists the extensions on the search path; `nk ext <name>` shows
one's ops, effects, capabilities and usage lines.

## Packages

`use` with a **schemed** source string loads a *package* — third-party
Nmerkar source resolved through a repo-local lockfile and a global
content-addressed store, granted capabilities per use site. A bare,
scheme-less `use "curl"` keeps its existing meaning (local mods manifest +
`-l<name>` link) unchanged.

### Sources

| scheme | form | ref resolution |
|---|---|---|
| `gh:` | `gh:owner/repo[@ref]` | `@ref` = tag or 40-hex sha; `@head` = branch tip; omitted = highest semver tag at install time |
| `https:` | `https://host/path[@ref]` | `.tar.gz`/`.tgz` archives, or a single file (the bytes are the identity — TOFU); a ref is advisory |
| `path:` | `path:<dir>` | local directory, read in place; takes no `@ref` |

Fetching is **driver-level** via subprocess (`curl`, `tar`, `git
ls-remote`) — the `cc` precedent; the compiler is std-only. **Compile never
fetches.** "Latest" exists only inside `install`, and the lockfile never
records it — only resolved, byte-exact pins.

### Content addressing (`nkph1:`)

A package's identity is a Merkle root over its **canonical file set**:
recursively collected, dot-directories skipped, only `.n`/`.nd`/`.ufm` and
the metadata file `nk.pkg` kept, each file LF-normalized (CRLF and lone CR
become LF; non-UTF-8 is an error), paths sorted, per-file SHA-256, root =
SHA-256 over `path\0blob-sha\n` lines, written `nkph1:<hex>`. Identical
files across versions share store blobs (dedupe for free). The store lives
at `~/.nk/pkg/` (`NKPKG_HOME` overrides; outside every sandbox workspace —
programs never write package bytes). The store is a cache, never a source
of truth; `nk pkg gc` removes roots unreachable from any `.nk/lock` under
the current directory.

### Lockfile, approvals, metadata

- `<project>/.nk/lock` — one line per pinned (source, version):
  `pkg source=<id> ref=<ref> sha=<commit-sha|-> root=nkph1:…`. Found by
  walking up from the main input's directory (like mods).
- `<project>/.nk/approvals` — content-roots a human approved:
  `approve source=<id> root=… date=… by=…`. Approval binds **(source id +
  root hash)** — content, never a name — and is orthogonal to what the
  package may *do* (capabilities live at use sites).
- `nk.pkg` (package root) — `name <x>` and `caps <cap> required|optional`
  lines: the **declared** capability contract the compiler enforces.

### Use sites, aliases, and `:` namespacing

```
use  := "use" [name] <string> ["policy" name] ["allow" cap+] ["deny" cap+]
```

`cap` is the same grammar `.ufs` uses (dotted names, `prefix.*`, bare `*`);
clauses appear at most once each, in fixed order, and a cap list ends at
the first non-capability token (identifiers legally cannot contain `.`).
Grant clauses are text-mode spellings; dense supports the plain
`use "source"` form only.

The optional leading name is the package's **alias** — its namespace
everywhere:

- **Labels** are addressable as `alias:name` (`'libdemo:double` calls,
  `'lib1:helper`). Package labels register under the alias via the standard
  per-TU mangling; `pub` marks the API contract (all labels are addressable;
  pub-ness is convention). Cross-package references always qualify — a
  package's own `use` of another package reaches it as `pkgname:label`.
- **Structs** register as `alias:Name`. Inside the package source, bare
  `Name` refers to its own struct; at use sites and in `_cast`/`_obj`/
  `_size_of`/`_offset` immediates the qualified name resolves (`_offset
  lib1:Pt.y`; `.` stays field-only — `:` namespaces, `.` is data depth).
- **Shared vars** mangle `alias__var` — a package's state is isolated from
  every other TU, so two versions of one package never alias.
- A package is **one namespace**: its files share it (duplicate labels
  across a package's files are a compile error). Multiple versions of one
  package load side by side under distinct aliases (same content under two
  aliases shares one parse; labels and structs twin under each name). A
  duplicate alias for two different roots is a compile error with the
  aliasing remedy. `use "a/lib@1" as`-style suffix aliases do not exist —
  the alias is the optional name before the source string.
- **Deps of deps**: schemed uses inside package trees resolve transitively;
  `install` pins them (reachability-pruned like direct uses).

**Zero privileges by default.** With no clause the grant is the empty set:

```
grant = ((policy ∪ allow) − deny) ∩ declared ∩ program policy
```

`deny` subtracts (plain set algebra — no specificity rules); `deny *` is
the explicit zero; the special policy `all` grants everything within the
program policy (available, discouraged: the install/compile reports render
it distinctly). Compile-time contract errors, in house style:

- an `allow` naming a capability the package does not declare —
  *grants X but Y declares no such capability*;
- a grant that starves a `required` capability — remedies ordered
  narrow (`allow X`) → named policy → `policy all` (discouraged).

Enforcement is two-layered:

- **Compile (grants)**: a package's translation units parse under the
  capability set built from the granted caps (the union over its use
  sites), so a gated op in package code outside the grant is the standard
  sandbox compile error naming the `package-grants` policy. First-party
  code is unchanged (program policy).
- **Runtime (ceiling)**: the baked program policy is the ceiling; the env
  var `NK_CAP_CEILING` (comma-separated caps to allow; empty = none) may
  restrict further at exec time and may only restrict. Every gated op
  checks the effective mask and dies loudly
  (`cap denied: X (runtime ceiling) in op_sh`) with its source site;
  `cap`/`caps` report `min(baked, ceiling)` so packages can degrade
  deliberately (`"proc" cap spawn fallback if_else`). A package's
  **required** caps are validated against the ceiling at startup — a run
  that starves them dies before any work happens
  (`package X requires capability Y — denied by the runtime ceiling`),
  while starved *optional* caps degrade or die at first use. The JS
  target has no ceiling (its `cap`/`caps` stay fixed).

### Resolution and compile

A `use "gh:a/lib"` with no ref is legal only when the lockfile holds
exactly one pin for that source; a pinned ref (`…@v1.2`) must match a pin.
Missing pin or an ambiguous bare use are compile errors naming the exact
`nk install` remedy. Package TUs load from the
store (root `main.n`/`main.nd` first, then others sorted; the package's
`.ufm` manifests prepend to its first TU exactly like local mods) and
merge via the standard MTU path — `pub` labels are the cross-TU API, all
other names stay file-local. Schemed packages never add `-l` link flags;
a package's own bare `use "curl"` flows through the mods path under its
grants. The wasm library build (`compile_js`) rejects package uses with
the install remedy.

### Install commands (both `nk` and `nks`)

```
nk install gh:u/r[@ref] | https://… | path:dir   fetch → hash → approve → store → pin
nk install DIR [--yes] [--locked] [--refresh SRC]  reconcile DIR/.nk/lock
nk pkg gc                                        sweep unreachable store roots
```

- **Reconcile** (`install DIR`): per schemed use — explicit ref resolves
  exactly; bare + pin re-fetches and verifies the root (mismatch = drift);
  bare + no pin resolves latest, reports, and pins. Pins no use reaches
  are pruned. Idempotent on a fully-pinned tree.
- **`--locked`**: verify-only — no writes, no approvals; any drift
  (content mismatch, missing pin, unapproved root, prunable pin) exits 1.
  The CI entry.
- **`--refresh <source>`**: re-resolve exactly one pin to latest (diff
  against the previously approved root + re-approval). No bare
  `--refresh` — upgrades are deliberate, one package at a time.
- **Approval**: a new root prompts (y/n) — non-interactive runs need
  `--yes`, which records `by=flag(--yes)`; `--locked` never approves.
  Agents can request; only humans (or an explicit flag) approve.
- Reports are TSV lines (`resolved`/`verified`/`updated`/`pruned`/`pin`)
  plus a paste-ready `use "…"@ref`.

### Tools (bins)

A package declares executables in `nk.pkg` (`bin <name> = <tu-file>`, one
line per bin). Installing a source that declares bins is a **tool
install**: after pin + approval, each bin is *compiled locally* from the
approved source bytes (compiler self-exec, `cc` as usual — never shipped
prebuilt) into `~/.nk/tools/bin/<name>`, registered in
`~/.nk/tools/registry` (name → source, root, grants, binary), and shimmed
into `~/.nk/bin` (atomic swap on upgrade; the install report suggests
adding it to PATH — nothing edits shell profiles silently).

- **Grants at install**: `nk install <src> --grant fs.read,proc` (defaults
  to all declared caps; a grant wider than the declaration is an error).
  The grants bake into the binary — running the tool directly executes
  with exactly what was approved at install.
- **`nk run <name> [--policy P] [args…]`** executes an installed tool;
  `--policy` translates to an `NK_CAP_CEILING` intersected with the tool's
  grants (may only restrict). Direct shim execution is the install-time
  grant set.
- **Invocation-relative workspace**: tool compiles bake the workspace root
  `.` — resolved against the *invocation* cwd at run time, never the
  install directory.
- **`nk tools list` / `nk tools rm <name>`** manage the registry;
  reinstall upgrades (latest, diff, re-approval, recompile).

### Signing (ed25519, RFC 8032)

A publisher proves content authorship with a detached Ed25519 signature
over the `nkph1:` root string. The package ships two root files:
`nk.pub` (64-hex public key) and `nk.sig` (128-hex signature over the
root). Both files are **excluded from the hashed set** — a signature
cannot sign itself, and a key rotation must not change the root (key
continuity lives in the approvals, which pin the publisher key per
approval record).

- **Author flow**: `nk pkg keygen` once (prints `seed=` / `pub=`; seed
  from `/dev/urandom`, keep it private) → commit `nk.pub` →
  `printf '%s' <root> | nk pkg sign <seed-hex> > nk.sig`. The root comes
  from a prior `nk install` of the envelope-free content.
- **Install**: the envelope is verified **before any approval gate** — a
  failing or malformed signature is a hard error
  (`signature verification FAILED … do not approve`), never a prompt.
  A verified pin records `sig=ok` in the lock; the approval record pins
  `key=<pub>`; a different key for the same source is flagged
  `PUBLISHER KEY ROTATED — verify out of band` in the approval diff.
- **Continuity**: a package that was signed turning up unsigned is drift
  (`--locked` fails; normal mode appends `[UNSIGNED after a signed pin]`
  to the approval diff). Tampered content against a valid envelope can
  never verify (the root is the content).
- Pins remain the floor: signatures vouch for *new* content; approvals
  stay the human decision. Sigstore-style keyless identity (OIDC → cert
  chains, `gh attestation`) layers on the same `sig=`/key-continuity
  records when a verifying tool is present.

### Repo toolchain (`.nk/tools`)

A repo may pin its tools mise-style: each line
`tool <name> = <source>[@ref] [grant <csv>]`. `nk install .` reconciles it
with the libraries — installing/verifying pinned tools so a fresh clone's
`nk install . --locked` brings back both the deps and the toolchain.

Gate: `sh comp/tests/pkg_gate.sh` — end-to-end against the committed
fixtures `comp/tests/pkgs/` (install, aliases/namespacing, grants,
ceiling, drift, prune, tools, `.nk/tools`, negative gates).

## Multiple translation units (MTU)

`nk main.nd lib.nd ...`: first input is the main TU (execution starts at its pc
0; a TU's top-level flow never falls into the next TU). Per-TU:

- Optional `MOD"name"` header; default is filename stem. Glyph v-names, ASCII
  labels, shared variables (declared in the TU's top-level prefix), and macros
  are file-local. Local variables are call-scoped.
- `PUB` before a label exports it to the global namespace; CALL/`'` resolve PUB
  names across TUs. Duplicate PUB = compile error. STRUCTs, IMPORT/EXTERN/USE
  are global (deduped).
- Encodings may be mixed (per-TU auto-detection).
- Implementation: per-TU lex+parse, one merged codegen, one C file, one cc run.

## Directory mode and init threads

Bare `nk` (or `nk somedir/`) discovers source files:

- **Root**: `main.nd`/`main.n` is the entry point (first TU, pc 0). Error if
  not found. Other `*.nd`/`*.n` in root are additional TUs.
- **Subdirectory with `init.nd`/`init.n`**: compiled as TUs; the init file is
  flagged as an init TU — its top-level code runs in a separate thread,
  automatically spawned before main starts. Recurses into nested init subdirs.
- **Subdirectory without init**: ignored. `mods/` is never scanned.

Init threads are detached pthreads; each gets its own `Ctx`. Shared variables
are visible across all threads (atomic snapshot reads, atomic RMW for
`x++`/`x+=`). Coordination via chans and PUB/CALL.

Explicit-file mode does no discovery and spawns no init threads.

## Garbage collection

Precise, non-moving mark-sweep. Handle stability (a handle is
never invalidated by a collection or by container growth — lists grow their
buffer in place, the handle never changes identity) keeps FFI, chan buffers,
and weave task results trivially safe.

- **Heap objects**: every tagged object allocated with a GC header, linked into
  a global list. Bodies holding cells (list/dict/arr/chan/obj) are scanned for
  children during marking; str/bitmap/bloom are leaf bytes.
- **Roots**: each `Ctx`'s data and call stacks, all shared variables,
  the full locals array of every `Ctx` (the innermost frame is where
  running code keeps its tensors; scanning conservatively past the frame
  pointer only over-retains, never frees live data), weave task results,
  chan queue contents, and per-thread temporary-root stacks (operands
  and in-progress results held in C locals across an allocation are stored
  there by runtime ops via `UF_PROTECT`/`UF_UNPROTECT`, published with
  release/acquire; thread-local destructor cleanup removes a worker's root
  registry entry when it exits, before a later collection scans the registry).
  Generated code materializes pending compiler temporaries onto the data stack
  before polymorphic helper calls that may allocate.
- **Untagged pointers** (`malloc`, `buffer`): never traced, never freed by GC.
- **Trigger**: bytes allocated since last collection exceeds threshold (default:
  max(1 MiB, 2× live bytes)), and explicit `gc` op (50). Adjustable via
  `NK_GC_THRESHOLD` env var or `--gc-threshold` runtime flag.
- **Concurrency**: collection is deferred while a weave or detached runtime
  worker is active. The collector cannot safely scan a worker's changing
  stack and locals during execution. Allocations made during this interval
  remain live, and the next allocation or explicit `gc` after workers finish
  triggers collection if the threshold has been exceeded. Large or long-lived
  concurrent workloads can temporarily retain substantially more memory.
  Hash-set misses are synchronized against concurrent allocation/rehashing.
- **Non-goals**: compaction, generations, incremental/concurrent marking.

## Concurrency — weave

`weave` is the single construct for task graphs, servers, and composable
multithreaded processes. Tasks are label-shaped: a block-level `name:`
inside `weave ... run|save` introduces a task (v16 removed the `task`
keyword — every block-level label in the block is one) and ends with an
explicit `ret`.

```
weave
  a:
    ret 1
  b: a!
    ret a 2 add
run
```

- **Task bodies** use label syntax. `name:` introduces a task; the body
  must end with `ret` (falling off the end is a compile error, exactly like a
  label). Bare `ret` returns `null`. The value named in `ret` becomes the task
  result; with fanout, each worker's `ret` value becomes one element of the
  published result list.
- **Inputs** are parameter bindings after the colon: `b: a!` makes task
  `a`'s result available as local parameter `a`; `_!` discards. Bindings are
  evaluated left-to-right, matching the label
  parameter convention.
- **Node vs function task**: a task whose every input bind names a sibling
  task (zero binds = source node) is a **DAG node** — scheduled by `run`/
  saved in a Weave value. Any other bind makes it a **function task**: a
  plain callable label with parameters, never scheduled (its body may be
  quoted as a callback from other tasks' bodies).
- **Fanout**: a numeric literal 1..64 before the label declares the worker
  count: `4 worker: item!`. Only the **first** input drives fanout and must be
  iterable (list/arr/tensor/chan/iter); additional inputs are broadcast
  (copied unchanged into every worker). Distribution is dynamic — items flow
  through an internal bounded chan and workers pull, so cheap workers never sit
  idle behind slow ones. A chan input drains until close; other iterables until
  exhaustion. Published result is a **list of per-item results in completion
  order**. Empty input → empty list. Count > 1 requires ≥1 input.
- **Static DAG**: node inputs must name node tasks in the same weave block
  (function tasks cannot be inputs); unknown input or cycle = compile error. Task bodies are self-contained (labels
  task-local; two tasks may reuse v-names). Shared variables cross
  task boundaries; local variables are per-task.
- **`run [terminal]`**: `run` with no name executes every task and leaves
  the last task's result on the stack. `run <name>`
  names a terminal task: the compiler walks the DAG backward from the terminal
  and executes only reachable tasks. Tasks not reachable from the terminal are
  **orphans** — they stay in scope, remain callable via `'name` at runtime, but
  their results are not auto-computed. The terminal's result is left on the
  stack after `run`.

  ```
  weave
    task data:
      ret 3
    task process: data!
      ret data 2 mul
    task summary: data! process!
      ret data process add
    task orphan:
      ret 999        ; not reachable from `summary` — never runs
  run summary        ; 9
  ```

- **`shutdown`** (op 24, no return value) inside any task sets the weave's
  drain flag: running tasks finish, the weave joins all running tasks, and
  `run` returns; tasks that never started stay pending (their results remain
  unset). After `shutdown`, execution continues until the task's `ret`. In
  server weaves it is typically called from a request handler when a shutdown
  path is hit.

  ```
  weave
    task serve:
      0 n!
      more step while
      ret
    more:
      ret n 100 lt
    step:
      n 1 add n!
      n 100 gte shut if
      ret
    shut:
      shutdown
      ret
  run
  ```

- **Runtime**: worker pool of `min(total declared workers, ncpu)` pthreads plus
  the calling thread. Each task runs with fresh data and call stacks; inputs
  are copied in as the initial stack in declared order. `spawn` target labels
  are ordinary labels subject to the same mandatory-`ret` rule.
- **Timing**: `NK_WEAVE_DEBUG` env var prints per-task wall time, declared
  workers, items processed, retries, tolerated failures to stderr.

`spawn` (200): run the target label on a detached thread with a fresh `Ctx`;
returns a cap-1 chan immediately. The label body must end with `ret` (falling
off the end is a compile error); its return value is enqueued and the chan
closed at body end — `dequeue` on it is a join. Bare `ret` returns `null`. An
uncontained `die` in a spawned thread kills the process.

## Text encoding

Lowercase ASCII mnemonics, whitespace-delimited. Same Tok AST as dense.

- Tokens split on whitespace; `;` comments; `"..."` strings may contain spaces.
- Bare decimal/hex/float literals self-evaluate; `_lit` stays for type ids and
  numbers.
- Names: label def `name:`, refs `'name`, variables `name!`/`name` (any
  identifier). Opcode mnemonics are reserved words.
- Mnemonics are full English words or `snake_case` phrases; the complete
  mapping is in the opcode reference tables above.
- `--emit-text` / `--emit-dense` round-trip between encodings. `--to-text` /
  `--to-dense` convert (writes `<stem>.n` / `<stem>.nd`, `-o` overrides).

## PRINT and SCAN

- **PRINT** (54): `v →`. `print` consumes the top-of-stack value and emits a
  type-aware, recursive representation. Top-level strings are printed raw (no
  quotes); nested strings and non-string values are rendered with unambiguous
  formatting. For formatted output, build a string with `format` and then
  `print` it.
- **format** (37): printf-style directives. `%d/%i/%u/%x/%X/%o` take i64,
  `%f/%e/%g` f64, `%s` a string, `%c` a code point, `%p` a pointer, `%%` a
  literal percent. A `*` width consumes an int argument (C semantics):
  `w 7 "%*d" format`. When an imported C variadic (e.g. `printf`) receives a
  Nmerkar string as a vararg, the ABI passes its character-data pointer, so
  `%s` prints the contents.
- **SCAN** (55): `fmt → list`. Each conversion reads stdin via fscanf:
  `%d/%i/%u/%x/%o` → i64, `%f/%e/%g` → f64, `%s` → fresh string handle. The
  returned list holds the converted values followed by the count. Input error
  aborts. Destructure with `list N get` or a bind list.

## Universal coercion

Coercion is uniform: instead of strict per-op type checking, values are
coerced based on the context in which they are used. The rules are the same
for every op; there are no per-op exceptions. (The opt-out is per value:
`strict` withdraws implicit coercion and `cast`/`parse_*`/`format_*` make it
explicit — see "Strictness" and "Casting".)

### Numeric context

`add`, `sub`, `mul`, `div`, `rem`, comparisons, and vector ops coerce operands
to numbers. Exception: a **raw pointer** (an untracked ptr — from `malloc`,
`buffer` data, FFI returns, or `strstr`-style interior pointers into string
data) combined with an int under `add`/`sub` performs pointer arithmetic and
yields a raw pointer (`p 8 add load` reads the next 8 bytes). Tracked handles
(strings, lists, dicts) are unaffected: they coerce by content as before — a
tracked string never enters pointer arithmetic; read its bytes with `get`
(`s i get`):

| Input | Result |
|-------|--------|
| int `42` | `42` |
| float `3.14` | `3.14` |
| str `"42"` | `42` |
| str `"0x1A"` | `26` |
| str `""` / whitespace | `0` |
| str `"hello"` | `NaN` |
| null / `0` handle | `0` |
| bool | `1` or `0` |
| list `[x]` | unwrap single element, then coerce |
| list `[]` | `0` |
| list `[x y …]` / dict / obj | `NaN` |
| fn (a label reference, e.g. a missing call quote: `1 sq add`) | `NaN` |

`NaN` propagates through arithmetic. Ops that must produce an integer truncate
`NaN` at the point of use, which is a die.

### String context

`concat`, `join`, `split`, `format`, and string ops coerce operands to strings:

| Input | Result |
|-------|--------|
| int | decimal string |
| float | decimal string or `"NaN"` |
| null / `0` handle | `"null"` |
| bool | `"true"` / `"false"` |
| list | `"1,2,3"` style join |
| list `[]` | `""` |
| dict / obj | `"[object Object]"` |
| typed array / tensor / matrix | raw handle digits (an address — unstable across runs; render containers with `print` or `to_json` instead) |

### Truthiness

`if`, `if_else`, `while`, `filter`, `any`, `all`, and bitmap ops use JS-style
truthiness. Falsy values: `0`, `""`, `null`, `NaN`, and empty collections.
Everything else is truthy (`1`). A fn cell as an `if`/`if_else`/`while` cond
is **called** (not itself tested); a fn cell in any other value position
(e.g. under `not`) is truthy.

### Tail-position if: early returns

When an `if`'s fall-through is only a value and the enclosing body's
`ret` (tail position), the branch target's `ret` **returns from the enclosing
label** instead of resuming after the `if`:

```
solve: r! cols!
  r cols r n lt rec if       ; tail position: only `1 ret` follows
  1 ret                             ; not taken: return 1
rec: r! cols! ... ret               ; taken: rec's ret returns from solve
```

This is the early-return idiom for called labels. The rule applies only in
real bodies (top level and outlined functions); inside inlined loop bodies a
target's `ret` still means "continue the loop", and `if`/`if_else` elsewhere
keep resume-after-branch semantics (the target's `ret` value is discarded).
A limitation to know about: called-label recursion that passes frames
through branch parameters can still mis-bind when a pass-through assignment
(`x!`) precedes the call (vstack pass-through leak). A call places the
callee's local frame past the caller's live slots (the caller body's slot
count), so nested calls cannot alias the caller's locals; spawned bodies get
a fresh `Ctx` and are unaffected.

### Equality

- `eq` uses loose equality (`==`): `"3" eq 3` → `1`, `null eq 0` → `1`. Two strings
  compare by content (two separately built `"ab"` cells are equal).
- `structural_equal` uses strict equality (`===`): types and values must match.
- `structural_not_equal` is strict inequality.
- `lt`/`gt` coerce both sides to Number for comparison.

### Collection coercion

Vector ops and the polymorphic core arithmetic (`add`/`sub`/`mul`/`div`, in
every elementwise/broadcast form) normalize a collection operand to a typed
array at the op boundary: a **list** becomes a typed array — int elements
stay int unless some element forces float (float tag, non-integral numeric
form, or no numeric form, which coerces to NaN exactly as in scalar
arithmetic) — a **bitmap** becomes the int array of its set-bit indices, and
a **scalar or string** operand becomes a one-element array by the scalar
numeric-coercion table (`"123" sum` → `123`). `array_get`/`array_set` are
exempt (raw, validation-free access). Bitmap ops coerce list/arr/tensor
operands to bitmaps via element truthiness. Conversion is one O(n) copy per
op — for hot chains convert once explicitly with `list type array`.

### When coercion dies

Only when the result is genuinely undefined, never on input type:

- Integer truncation of `NaN` or `Infinity` (`div`, `rem`).
- `mean` / `min` / `max` on empty collection.
- Length mismatch in elementwise ops (core `add`/`sub`/`mul`/`div`,
  `array_max`/`array_min`, `array_where`).
- A vector-op **element** that is a dict, obj, chan, multi-element list, or
  raw pointer (no numeric form at all) — the die names the index and the
  remedy; a non-numeric **string** element instead coerces to a NaN float
  element, mirroring scalar arithmetic.
- A vector-op **operand** with no numeric form (dict, obj, chan, bloom,
  iterator, raw pointer).

## Strictness

`strict` (215, 🔒, `v → v`) and `loose` (216, 🔓, `v → v`) are **postfix,
purely compile-time** annotations on the value at the top of the hidden
stack. They have no runtime representation — the markers are erased after
static analysis, and the generated machine code contains no trace of them.

`expr strict` marks the value produced by `expr`: **from then on that value
can never be coerced implicitly** — any op that would perform implicit
universal coercion on it is a **compile error**. From that point the value
must be coerced *explicitly*: `cast`, `parse_int`, `parse_float`,
`format_int`, `format_float`, `to_json`, or `structural_equal` (instead of
`eq`). `expr loose` removes the marking. Both are erased after the static
analysis — no runtime operations are generated for them (a program with all
markers removed compiles to the same machine operations).

Semantics:

- **Property of a value, not a variable.** The bit follows the value through
  copies (`x y!`), stores (`7 strict x!` makes `x`'s current value strict; a
  later plain `8 x!` makes it loose again), list/dict literals (a container
  built from a strict element is strict), and ops.
- **Contagion.** Any op that consumes at least one strict *value* operand
  makes every variable that supplied a value operand to that op strict, and
  the op's outputs strict. Strictness overrides looseness: a `loose` result
  becomes strict again the moment it flows into an op with a strict operand —
  only an explicit `loose` clears the property. Fn cells (bare label-name
  references) are opaque values and never taint or get tainted.
- **Compile errors.** An op that performs implicit coercion — numeric context
  (`add sub mul div rem pow sqrt inc dec lt gt lte gte eq`), string context
  (`concat join split format find replace_all regex_* trim uppercase
  lowercase starts_with ends_with slice glob_match`), truthiness (`not
  orelse`, an `if`/`if_else` condition, and the value returned by a `while`
  cond label or a `filter`/`any`/`all` predicate), and collection/element
  coercion (the vector family, `array`/`tensor` element copy, `add_to`/
  `field_add_to`/`field_inc`) — rejects a strict operand with a compile error
  naming the op, the variable, and the remedy. Non-coercing ops (the
  container protocol, `print`, `length`, `type_of`, `copy`, channel and
  atomic ops, the explicit converters, `cast`, `structural_equal`, …) accept
  strict values and propagate strictness.
- **Interprocedural.** A call argument's strictness flows into the
  callee's parameter bindings; a callee's return value is strict if any of
  its `ret` operands is strict. Elements of a strict collection are strict
  inside callback labels (`filter`, `array_map`, `file_fold_lines`, …).
  Static Weave DAG edges are also tracked for both `run` and `save`: a
  strict producer return taints the receiving task's input parameters,
  including fanout elements, and a coercing use names the producing and
  consuming tasks in the diagnostic.
- **Fallbacks.** Opaque regions (syscalls, FFI, statically unknown stack
  shapes, or a graph whose metadata is unavailable) poison the static taint:
  no error, no propagation — the same conservative stance as the
  strict-arity check.

```
5 strict x!                      ; x holds a strict 5
x 5 structural_equal print      ; ok — 1 (structural_equal never coerces;
                                 ;  the result is strict, print accepts it)
x 5 eq                          ; COMPILE ERROR — eq coerces
"41" strict parse_int            ; ok — explicit conversion; result is strict
"41" strict parse_int loose 1 add ; 42 — loose before arithmetic
[1 2] strict nums!
nums 'big? filter ...           ; elements are strict inside big?
big?: n! n loose 2 gt ret       ; loosen the element before comparing
```

Strictness is the static discipline that pairs with `cast`: implicit
coercion is the default; `strict` withdraws it per value, and
`loose`/`cast`/`parse_*`/`format_*` restore it explicitly.

## Concrete grammar

Whitespace/comments skipped between tokens. Chat delimiters U+13100..13108
stripped anywhere.

```
program      := token*
token        := number | string | literal | varset | varget | labeldef | jump | op | directive
number       := ['-'] lrun ['.' lrun] ['e' ['-'] lrun]
             ; text mode also accepts ASCII decimal/hex/float literals
string       := '"' ... '"'
literal      := '[' token* ']' [<type> ('array' | 'tensor')]
             | '{' token* '}'           ; dict literal; element count must be even
name         := [a-zA-Z][a-zA-Z0-9_]*    ; must NOT start with '_' (reserved for _-prefixed ops)
varset       := name ('!' | setv-glyph)       ; store and pass through
             ; (local and shared alike — v15.1)
destructure  := name '#' [key] | '_' '#'      ; v15.1: bind parts of the structure
             ; on the stack (positional slot, or dict key / obj field);
             ; the structure itself stays on the stack
varget       := name                          ; v15: bare name = implicit load
labeldef     := name ':' [param]*             ; params: name! | _!
             | name labeldef-glyph            ; dense: v-run + 🏷 marker
jump         := "'" name
op           := opcode-glyph | text-mnemonic
             ; text mode: immediate-operand ops are _-prefixed — see section below
directive    := import c"name"(params)->ret | export "name" | extern "sym"
             | use [name] <string> ["policy" name] ["allow" cap+] ["deny" cap+]  ; packages: cap = .ufs capability pattern
             | macro name { token* } | struct name { field:type, … }
             | use "name" | mod "name" | pub <labeldef>
             | weave task* run [name]
task         := [<count>] task name ':' token*   ; body must end with ret
```

`ret` is a prefix keyword: `ret [expr]` where the operand expression runs until
the next statement boundary (label, directive, task, another `ret`, or a
literal closer). `ret a b c` builds a list from the operand's values.

A run of consecutive `destructure` tokens is a **destructuring bind run**
(see "Destructuring (`#`)"): each `name#` binds the next positional slot of
the structure on the stack (or the named dict key / obj field), `_#`
discards a slot, and the structure itself remains on the stack. Every bind
must resolve or the program dies at the site. `_!` is only a label or task
parameter bind.

Quotation-taking ops (if/if_else/while/for, try/retry, filter/any/all,
array_map/array_reduce, iter_map/iter_filter, file_each_line/file_fold_lines,
bfs/dfs/find_first, spawn, group_by/aggregate, fanout bodies) take label
addresses on the hidden stack — written `'<label>` — resolved by the compiler.
`break`/`continue` valid only inside a lexically enclosing `while`/`for` body
in the same function (compile error otherwise).

## Immediate-operand opcodes (_-prefixed, text mode only)

Opcodes starting with `_` take a **compile-time immediate**: the next source
token is consumed as a label name, type name, or numeric operand at compile
time. The immediate operand never touches the runtime stack — the value it
denotes is baked into the generated code or resolved to an address by the
compiler.

Syntax categories (three, not two): **stack ops** (`add`, `print`) read
operands from the hidden stack at runtime; **immediate ops** (`_lit`,
`_str`) are *runtime instructions* whose operand is a compile-time
immediate — the `_` prefix marks exactly this; and **directives** (`use`,
`import`, `extern`, `export`, `mod`, `pub`, `macro`, `struct`) are
compile-time only, with no machine existence — they never emit an
instruction. Directives are unprefixed because `_` means "immediate-operand
runtime op", not "compile-time"; they appear in the opcode tables and carry
dense glyphs only because dense encoding needs every syntactic element
expressible as a single-token glyph, and the slot space is that encoding
space. A directive keyword glued directly to its quote (no space between
keyword and string) is a lex error with the remedy
`write a space: use "name"` — directives are separate whitespace tokens.

All other opcodes operate purely on the runtime stack.

This makes the distinction visible at a glance: `_lit 3` consumes the
token `3` at compile time, whereas `add` reads its inputs from the
hidden stack at run time. The call form `'foo` is the v16 replacement for
the retired `_call foo` — a prefixed label operand with no `_`.

User-defined identifiers (variables, labels) may **not** start with `_` —
the prefix is reserved for these opcodes.

Dense/glyph mode is unaffected: glyphs dispatch by codepoint, not by name,
so no prefix is needed (or possible) there.

| mnemonic | opcode | immediate operand | stack effect |
|----------|--------|-------------------|--------------|
| `_lit` | LIT | number / type glyph / type keyword | → v |
| `'label` | CALL | label name | call (see notes; text spelling is the `'` prefix) |
| `_syscall` | SYS | syscall number | args… num → ret |
| `_str` | STR | string literal | → h |
| `_size_of` | SIZEOF | type name / Struct name | type → n |
| `_offset` | OFFSET | `Struct.field` | → n |
| `_obj` | OBJ | type name (struct id) | → h |
| `_cast` | CAST | type name — `int`/`float`/`ptr`/`byte` or a struct name | v type → v' (static) |
| `_array` | ARR | type name | len → h |
| `_tensor` | TENSOR | type name | len → h |

### Dense tag glyphs (v15)

A **struct**-name immediate cannot be slot-encoded (dense names are slot
glyphs; struct names are global strings that must survive literally), so in
dense mode each of the four struct-name immediates is spelled with a
dedicated single-token tag glyph followed by the ASCII name:

| text | dense | folds to |
|------|-------|----------|
| `_size_of Point` | `📏Point` | constant `Point` size (op compiled out) |
| `_offset Point.y` | `📍Point.y` | constant field offset (op compiled out) |
| `_obj Point` | `📦Point` + OBJ glyph | `size \| sid<<32` immediate + runtime alloc |
| `_cast Point` | `🎭Point` + CAST glyph | `1000+sid` immediate + runtime checked cast |

The v14 `@sizeof:`-style sentinel idents are removed: `@` no longer appears
in any encoding. (A handful of further `@`-prefixed idents — `@flush`,
`@liststart`, … — are compiler-internal, injected during parsing, never
valid in source, and rejected by the text lexer.)

## Codegen notes

Pipeline: tokens → parser (labels/macros/structs/imports/locals, one TU) →
`front::compile` (merge + whole-program passes, one definition) → C with
computed-goto threaded interpreter → `cc -O3 -w` (`-O0 -g` under `--debug`).
Emitted C and JS are deterministic — hash-map order never reaches the
text — and `comp/tests/emit_snapshot.sh` holds the SHA-256 digests of both
for the parity corpus. The C runtime's source is `comp/runtime/c/*.inc`
(embedded in order; `prelude.c` there wraps it for tooling and must compile
under `-Wall -Wextra -Werror` — `comp/tests/runtime_check.sh`).

CLI modes: `nk prog.nd` (compile + run; the binary is kept in the per-user
compiled-program cache described below);
`nk -c prog.nd -o bin` (compile only); `nk --emit-c prog.nd` (dump C); `--emit-text`/
`--emit-dense` (encoding conversion); `--to-text`/`--to-dense` (convert). First
positional arg is a file if it exists, otherwise inline source. Everything after
`--` is forwarded as program argv.

**`--compiler-backtrace` / `--compiler-backtrace=full`**: enables the Rust
compiler's short or full panic backtrace, respectively. This diagnoses failures
inside `nk`/`nks`; it does not affect the generated program. The flag is handled
before normal CLI parsing so argument-parsing panics are covered. A matching
string after `--` remains a program argument and does not enable backtraces.

**`--debug` / `-D`**: compiles in debug mode (`cc -O0 -g`). Disables local-variable
register caching so locals are always memory-resident and accurate. On any fatal
runtime error (`die()`), prints a crash dump to stderr with: call stack (label
names + PCs), local variables per frame (names + values), and shared variables
(names + values). In normal mode, no metadata tables are emitted and `die()`
behaves as before. Debug binaries are cached separately.

Always-on (non-debug) error messages include the operation name and stack depth:
e.g. `stack underflow in op_print (sp=0)`, `stack overflow in op_push (sp=1048576)`.

Codegen optimizations (`comp/src/gen.rs`):
- **Basic-block virtualization**: within straight-line blocks, ds writes/reads
  become C locals; spilled to real ds at jump targets and control-flow edges.
- **Type specialization**: when both arithmetic operands have known types,
  emits raw C arithmetic (no tag checks), enabling SSE/autovectorization.
- **FOR inlining**: a FOR preceded by ADDR of a compile-time-known label, whose
  body is structurally inlinable, becomes a direct C `for` loop over a renamed
  inline copy. Depth cap 8.
- **Deferred variable stores**: SETV writes a temp cache within a block; dirty
  temps flushed at block boundaries.
- **`shr` literal fold**: `a b shr` folds to raw C `>>` only when the shift
  amount is a literal in [0,64) and the operand type is Int; everything else
  calls `uf_cshr` (logical shift; dies on non-int or out-of-range, per the
  opcode table). A raw C `>>` on a shift count ≥ the width is UB, so only the
  safe literal range is folded.

Linking: always `-lpthread -lm` plus `-l<name>` per USE.

**The compiled-program cache.** The key is a 64-bit FNV-1a hash of every
translation unit's source, the loaded manifests, the package pins and grants,
the effective capability set, the device mode, the compiler binary's mtime
and version, and the link line — so a rebuilt compiler or an edited source
never reuses a stale binary, and debug/profile/coverage builds are separate
entries. The cache is a per-user directory, never a shared temp dir:
`NK_CACHE_DIR`, else `$XDG_CACHE_HOME/nk`, else `$HOME/.cache/nk`. It is
created `0700`; a cached binary is executed only when it is a regular file
owned by the current user with no group/other write bits (anything else is
discarded and rebuilt); every new binary is published by an atomic rename
as `0700`; and the total size is bounded by `NK_CACHE_BYTES` (default
512 MiB) — the oldest-compiled binaries are removed first. `NK_CC` names the
C compiler when `cc` is not the one wanted.

**`--dump-ir[=after=<pass>]`** prints the compiled program's instruction
image and exits without generating code: one line per instruction with its
source line and file, then labels, variables, strings, and per-label
metadata in sorted order. Without a value every whole-program pass is
shown (`merge`, `sends`, `aliases`, `arity`, `strict`); `after=<pass>`
shows one. It is the front end's regression oracle
(`comp/tests/emit_snapshot.sh --ir`). Legacy `$TMPDIR/nk-cache`
directories are no longer read.

## Uruk

**Uruk** is the first extension (`extensions/uruk`, loaded with
`use "uruk"`): a native HTTP host in which a Nmerkar program is a web
application. This section specifies the host as it stands. The proposal
(`extensions/uruk/Nmerkar-Uruk.md`) is implemented through durable per-item
fanout, typed browser/worker boundaries, a bounded prestarted invocation
pool, and a parent-validated typed channel. Deployment-specific limits are
called out below rather than being hidden by the acceptance runner.

### The ops

| Spelling | Effect | In source order |
|---|---|---|
| `urmodel` | `2 0` | name schema → : register a persistent model |
| `urpage` | `2 0` | route handler → : register a GET handler that returns HTML |
| `urapi` | `2 0` | route handler → : register a GET handler whose shown values are its JSON |
| `urpublic` | `1 1` | handler → handler: the next `urpage`/`urapi` registration allows anonymous reads |
| `urme` | `0 1` | → `{id name}`: the signed-in principal, or null in an anonymous request |
| `uraction` | `1 0` | handler → : expose the label to the browser as a POST action |
| `urshow` | `1 0` | named value → : publish the binding in this handler; a ticket publishes its current result state |
| `urfield` | `2 1` | record-id `"Model.field"` → value: an authorized model field |
| `urfields` | `1 1` | list of read descriptors → list of values in descriptor order |
| `urinvoke` | `2 1` | input worker-name → value: invoke a registered read-only worker operation |
| `urworker` | `2 0` | name callable → : register a read-only worker operation before `ret urserve` |
| `urwrite` | `3 0` | record-id `"Model.field"` value → : stage one change in the action's transaction |
| `urwrites` | `1 0` | list of write descriptors → : stage and coalesce changes across rows and models |
| `urlink` | `3 0` | source-id `"Model.ref"` target-id → : stage a validated many-to-one reference |
| `urhtml` | `1 1` | markup → page: render the template with the shown values |
| `urserve` | `0 1` | → status: run the host and return its exit status at shutdown |
| `uron` | `2 1` | callable pool → target: bind a label to a named worker pool |
| `urjob` | `2 1` | args target → ticket: submit a durable single-label run |
| `urbackground` | `2 1` | args target → ticket: submit durable work without waiting for its result |
| `urdefer` | `2 0` | delay-ms reason → : defer the current trusted worker step without consuming its retry budget |
| `urinput` | `0 1` | → value: the frozen argument of the currently running worker step |
| `urevery` | `2 0` | target interval → : register recurring work |
| `urstatus` | `1 1` | ticket → str: the job's queued/running/done/failed/cancelled state |
| `urresult` | `1 1` | ticket → value: wait for the job result (bounded by `URUK_JOB_WAIT_MS`) |
| `urevents` | `1 1` | ticket → list: the job's durable event history |
| `urcancel` | `1 1` | ticket → str: request cancellation |

The original names remain as deprecated compatibility aliases during the
migration: `model`, `page`, `public`, `me`, `api`, `serve`, `action`, `show`,
`read`, `worker`, `write`, `html`, `on`, `job`, `input`, `every`, `status`,
`result`, `events`, and `cancel`. New code should use the `ur...` names. All
are native only. `urmodel`, `urpage` and `urapi` belong to startup, before
`ret urserve`; in a handler they die.

### Durable jobs and the build plan

`on` accepts a callable label or a saved Weave value and a pool name; `job`
submits it with frozen arguments. A list argument spreads over a label's
parameters. Saved Weaves are persisted as one step per task: dependent steps
wait for predecessor results, fanout expands into independently leased item
steps with a coordinator that collects their results in completion order, and
a single terminal publishes its result. Multiple
terminals produce a dictionary from `result`; showing the ticket itself
requires an explicit projection. Tickets are maps containing the job id. The
`status`, `result`, `events`, and `cancel` operations provide both the postfix
surface and the `'ticket.status`-style receiver methods through the runtime's
extension-send fallback. In Uruk programs, `apply` on an `on` target is a
synchronous call in the named pool. It uses a JSON-only call record and the
same argument/result schemas as durable workers. A supervised request delegates
that call to the trusted parent’s pool instead of attempting to fork or start
a pool inside the restricted child; ordinary list-function `apply` is unchanged.

The jobs ledger is SQLite (`link sqlite3`). `URUK_DB` selects its path (the
default is `uruk.sqlite3`); it opens at `serve` when `URUK_DB` is set, or on
the first job operation. Jobs, steps, events, and schedules survive restart.
Workers use leases, bounded retries (`URUK_JOB_ATTEMPTS`), cancellation, and
name-based label recovery. `URUK_POOLS` configures named pools. The host
exposes `/_uruk/jobs/<id>`, `POST /_uruk/jobs/<id>/cancel`, and the SSE
endpoint `/_uruk/stream` with `Last-Event-ID` and `cursor` replay. A deployment
may set `URUK_OPERATOR_TOKEN`; a request with `X-Uruk-Operator: <token>` may
inspect and cancel any job, while ordinary requests remain owner-scoped. The
browser consumes the stream, ignores stale job generations, and applies a
refresh-and-patch on terminal events while preserving drafts. Showing a
ticket publishes pending, result, or error state. The browser supplies the
page path with `__path`; for a captured private route, the host also checks
that the session has a current owned row matching the capture on that route
before authorizing the subscription (other captures, such as a job id, are
authorized by the job's own scope). Scope tokens are complete `Model#id;`
entries; malformed or truncated scopes fail closed. Cursor-only clients remain
supported. Event publication rechecks the job's recorded resource scope against
the current row owner; a revoked viewer's stream closes instead of publishing a
result. Ticket operations enforce the same principal as the HTTP job endpoint.

When `URUK_DB` is set, model rows are also persisted in the same SQLite
ledger and reloaded at startup; without it, the model store remains
process-memory. Action commits use one SQLite transaction for changed model
rows and staged jobs, including when only the jobs are durable, with
model-table backups and rollback on persistence or submission failure. A row
with several changed fields is written to the ledger after all fields have
landed. Page data and action requests carry contract version 1. The compiler
emits action parameter names, types, and model-write fields, plus label
parameter/result schemas and optional integer bounds; known action types are
validated for legacy and versioned requests alike. Parameter fields and the
supervised write allowlist are separate contracts: an action may write any
number of fields independently of its arity, including writes in static helper
calls. Write operands are recognized through casted values, including Boolean
literals. A dynamic label without a complete argument and result schema is
refused before invocation; schema-less values are never passed through
unchecked.

### Background execution and deferred continuation

`urbackground` is the non-waiting form of durable submission. It uses the same
ledger, idempotency, pool, authorization, and saved-Weave machinery as `urjob`;
the caller receives a ticket and does not wait for the graph to finish. It does
not require a fork or a second queue implementation.

A pool named in the comma-separated `URUK_TRUSTED_POOLS` environment variable
may execute a synthetic request-scoped unit of work in the parent host. That
context carries the job's recorded user ID and allows the existing model read,
write, and commit paths to be used with the usual owner and revision checks.
Every other pool, including workers in a non-supervised host, remains
read-only unless its name is explicitly trusted. Trusted pools are a deployment
security boundary, not a capability granted by application source.

`urdefer` is available only inside such a trusted worker step. It unwinds the
current label through the contained worker-call boundary, clears the lease, and
marks the step ready after the requested delay. Deferred steps preserve their
graph dependencies and do not consume the failure-retry budget. A deferral is
refused if it would discard staged model writes or job submissions. The jobs
and steps tables have `available_at` columns, with idempotent migrations for
existing ledgers; claims select only steps whose delay has elapsed.

For Uruk programs, registered route, action, worker, and saved-Weave entry
parameters start strict, and worker/task results start strict when delivered
across a boundary. `urinput`, `urfield`, `urfields`, `urinvoke`, ticket
`urresult`, `urme`, and named values published by `urshow` also enter strict;
the deprecated `read`, `result`, `me`, and `show` aliases retain their behavior. A coercing operation in
one of those contexts requires an explicit `loose` conversion (and usually a
following `strict` for the result); dynamic fn cells remain subject to the
host's runtime schemas. The same strictness analysis runs before native and
JavaScript code generation, and saved-Weave diagnostics name both task labels.

The compiler's `uruk` pass records a build plan for Uruk programs and emits
`uf_uruk_ltab`, a name/arity/code-address table used by template calls into
application labels and by parent-side action/worker recovery in multi-TU builds.
Structural route/model/action checks and statically
visible template-content violations — unknown actions or values, malformed
expressions, missing/ambiguous/extra form controls, and argument-count
mismatches — are compile-time diagnostics. Dynamic registrations and dynamic
fn cells still require host validation; missing schemas fail closed rather
than allowing an unvalidated value. The `nk uruk dev/build/explain/test`
commands are implemented; builds also emit a `.client.js` module containing
only reachable pure helpers and a `.uruk.json` deployment manifest with the
pure policy, routes, models, actions, parameter types, job grants, and
supervisor flag. Hydration also carries each exposed action's browser-parameter
names and types. Numeric and Boolean form controls are decoded only when they
arrive as URL-encoded form fields; arbitrary JSON payloads keep their JSON
types, so a numeric string in a typed integer field is rejected. Ticket
`result` and `show` validate the delivered value against the producing label's
schema, including each element of a fanout result. Action job grants name the
callable labels and saved-Weave tasks that the action may submit; the parent
rejects an ungranted staged job before committing it. `nk uruk test` runs the
disposable host smoke check and the complete proposal acceptance table through
`extensions/uruk/tests/acceptance.sh`; a required skipped browser or identity
check is a failure, not a pass.

Fanout coordinators are expanded exactly once into durable child steps with
`fanout_parent` and `item_index`. Each child has its own lease, retry, and
recovery record; the coordinator's `fanout` count bounds how many item steps
may be running at once. When all children finish, the coordinator stores the
completion-ordered result list and releases dependents. Empty inputs complete
the coordinator with `[]`. Item-scoped `input` and claim events carry the item
index. `URUK_FANOUT_MAX_ITEMS` (default 1024) bounds the number of items one
submission may expand.

### Isolated invocations

Set `URUK_SUPERVISOR=1` to run application requests and worker claims in
single-invocation child processes; `nk uruk dev`, `nk uruk build`, and
`nk uruk test` enable it automatically in the delivered artifact. The trusted
parent retains the HTTP listener, sessions, and
ledger writers. Children receive a clean environment, closed inherited
descriptors other than the ledger/WAL/SHM files, `PRAGMA query_only=ON`, an
empty runtime capability ceiling, resource limits, a Linux seccomp policy,
and parent-death signalling. Results and staged writes/jobs cross through
bounded shared memory; the parent validates and commits them. The parent also
merges rows first seen by the child, including rows created by a first write,
while preserving the session's original revision for conflict checks. A bounded
pool of prestarted one-invocation children reduces startup latency. Parent-side
state epochs invalidate stale warm children, and dispatch-time shared-variable
snapshots keep scheduler updates from causing stale retries. Synchronous
`on … apply` requests use the parent’s typed channel and pool. Scheduled jobs
are marked in the ledger and ordinary work is claimed first, preventing timer
backlogs from starving requests.

`URUK_SUPERVISOR_TIMEOUT_MS`, `URUK_SUPERVISOR_MEMORY_BYTES`, and
`URUK_SUPERVISOR_CPU_SECONDS` bound wall time, address space, and CPU time;
`URUK_SUPERVISOR_DEBUG=1` retains child diagnostics. A timeout kills the
invocation without committing its staged work, and the next request starts
with fresh process state. The channel carries release/entry/request identity
and read/write/job masks; the parent verifies it before accepting results.
Untrusted deployments that require a separate OS identity fail closed when
that identity cannot be established. `URUK_SUPERVISOR_UNTRUSTED=1`,
`URUK_SUPERVISOR_REQUIRE_IDENTITY=1`, or `URUK_SUPERVISOR_UID` requests the
check; a successful UID transition requires a privileged integration
environment and is not claimed by the unprivileged gate.

### Exact integers at the browser boundary

JSON numbers outside JavaScript's safe-integer range are written as
`{"$i64":"decimal"}` rather than as lossy JSON numbers. Uruk decodes that
tag recursively into a Nmerkar integer, including action arguments. The
browser revives it as `BigInt` and tags outgoing `BigInt` values only outside
the safe-integer range. Small integers retain their ordinary JSON
representation. Display of an integer in HTML remains exact decimal text.

### Routes and the request

A route pattern is `/`-separated segments of letters, digits, `_` and `-`,
or `:name` to capture that path segment (at most 16 segments). `/_uruk/` is
the host's own prefix. Two routes of the same shape — equal segment count,
equal literals, a capture wherever the other has one — conflict, and the
second registration dies at startup. A captured path segment is an integer
when it is all digits, else a string. A route may capture no more segments
than its handler declares parameters.

Routes answer `GET` and `HEAD`; anything else is `405`. A route is
authenticated unless registered after `public`. Each request runs on a
fresh context inside a collector region, and the whole of it is contained:
nothing a client sends can end the process — a `die` in a handler is that
request's failure.

A handler that dies has **failed** and answers 500; its message goes to the
server log and not to the client. A handler that **refuses** a request —
`read` and `write` do, for a bad id, a wrong type, another principal's row,
a stale revision — answers that refusal's status with its message. Every
error the host emits as JSON is `{"ok":false,"error":"<message>"}`.

**Sign-in.** `POST /_uruk/login` with a form field or JSON member `user`
starts a session (cookie `uruk_sid`: `HttpOnly; SameSite=Lax; Path=/`, seven
days). With `Accept: application/json` it answers
`{"ok":true,"user":…,"id":…}` (401 for an unknown user); otherwise it
redirects to the `next` query parameter when it is a local absolute path
(one leading `/`, not `//` or a control-character path), else to `/`. The
sign-in form an anonymous page request receives posts with `next` set to the
page asked for. `POST /_uruk/logout` drops the session. `GET /_uruk/me` answers the
principal as `{"id":…,"name":…}` or `null`. An anonymous request for an
authenticated page receives the sign-in form with 401; for an endpoint,
401 JSON. Users come from `URUK_USERS` (default `alice:1,bob:2`).

### The store

A model is a name and a schema, a dict `{ field type … }` of scalar types
`int`, `str`, `float`, `bool`, plus `ref:OtherModel` for a many-to-one integer
reference. Model and field names are identifiers of at most 63 characters
(letters, digits and `_`, not starting with a digit), so the `Model.field`
and `Model#id;` scope encodings stay unambiguous. A field named `owner` is an
`int`, and with it each row belongs to the principal whose id it holds
(**the owner rule**).
Writing `owner` is an explicit transfer by the current owner; after the
commit the former owner no longer has access, and event publication and
reconnection recheck the new owner. Every record has an integer key `id` — a
positive integer — and a `revision`. By default the store is this process's
memory; when `URUK_DB` names a SQLite ledger, model rows are persisted in
`uruk_rows`, reloaded at boot, and committed atomically with their jobs.

- `urfield` (record-id then `"Model.field"`) answers the field's value. A
  record that does not exist yet reads as its type's own value — an empty
  string is a value — and the first `urwrite` creates it, at revision 1.
  `urinvoke` (input then worker-name) invokes a worker registered with
  `urworker`; an unknown name dies. The deprecated `read` accepts either form.
- `urfields` accepts a list of `{ "id": int, "field": "Model.field" }`
  descriptors (or `[id, field]` pairs) and returns values in input order.
  Every descriptor is authorized and revision-checked when resolved. These
  ordinary dictionaries are identity references, not capabilities and not
  native pointers; they cannot cross request boundaries.
- `urwrite` (record-id, `"Model.field"`, value) checks the value against the
  field's type (400) and the owner rule (403), and stages the change; it is
  a change only inside an action (else 405). `urwrites` accepts a list of
  `{ "id": int, "field": "Model.field", "value": value }` descriptors (or
  `[id, field, value]` triples), stages all of them, and coalesces them per
  row at commit. The staged writes of an action apply together or not at all
  when the action succeeds, and each written row's revision steps once.
  Reads after a staged write see the newest pending value in that action;
  commit still validates the original expected revision.
- For supervised builds, literal `urwrites` descriptor lists contribute their
  field operands to the action's write allowlist. Computed descriptors are
  runtime-validated but do not receive invented compile-time grants; use
  explicit `urwrite` sites when a dynamic action must be supervised.
- `urlink` (source-id, `"Model.ref"`, target-id) stages a many-to-one
  reference after checking that the target exists and is authorized under
  the target model's owner rule. A target created earlier in the same staged
  transaction is recognized. Links do not implicitly traverse graphs;
  many-to-many links are not part of this operation.
- **Revisions.** The host tracks, per session, the revision of each row the
  principal was last shown. A request starts from that record and its reads
  bring it up to date. A write runs against the revision the request *began*
  with — what the author was shown, which an action's own later read cannot
  move — or, for a row the session had not seen, against the request's own
  read. At commit, under the model's locks, every row must still be at that
  revision and still be the principal's: else nothing is applied and the
  action answers 409 (`revision conflict`) or 403. A write to an existing
  row the request never came to know is refused with 428.

### Shown values, pages and endpoints

`show` publishes a value under the name of the variable just stored or
loaded (`text! show`, `body show`); a name is local to one handler
invocation, and showing the same name again replaces its value. An `api`
handler's response is its shown values as a JSON object, in show order.
A `page` handler returns `html`'s page.

**A template** is a string — a Nmerkar double-quoted one, so it cannot
contain a double quote (escape it as `\"`; literals in it are written with
single quotes); braces in it belong to the template and `{{` and `}}` are
the braces themselves. `{expr}` is evaluated against the shown
values. An expression is a shown value's name; a literal (`'text'`,
`"text"`, `true`, `false`, `null`, a number); a call in call syntax of a
runtime op — `format_int`, `format_float`, `to_json`, `uppercase`,
`lowercase`, `trim`, `length`, `not`, `eq`, `lt`, `gt`, `add`, each with its
Nmerkar meaning — or `c ? a : b`. Anything else is an error, as is a value
that was not shown.

Each destination encodes its value: text as `&`, `<`, `>`; an attribute
value also `"` and `'`. In text an expression becomes
`<span data-uruk-b="<n>">…</span>`; in an attribute it is the value, and the
tag carries `data-uruk-ab="name=<n>"` for each bound attribute. A **text
element** (`textarea`, `title`, `option`) holds escaped text, no span, and
is marked `data-uruk-t="<n>"`. A **raw-text element** (`script`, `style`)
and a comment are copied as they are — braces inside a script belong to
JavaScript. `<n>` is the expression's index in the page's expression table.

**Event bindings** are `onSubmit={updateText}` or `@click='clearText()'`.
The attribute itself never reaches the page: the tag carries
`data-uruk-ev="[["submit","updateText"],…]"` — a list of `[event,
action-expression]` pairs — and the browser runtime generates the listener.
The action — the name the expression starts with — must be one this page's
handler has exposed. An event attribute with any other content is an error.
As in any HTML, an unquoted attribute value ends at its first space: a
binding with spaces in it (`onClick='{clear("a b")}'`) must be quoted, and
unquoted it is an error.

A template that cannot be rendered — an unknown name, a binding to an
action the page does not expose, a malformed expression — fails the request
once, at the end: the handler has failed (500), and the log reads
`template: {<expr>}: <reason>`.

The page is the rendered template with its **data block** before `</body>`
(or wrapped in a minimal page when the template has no `<html>`):

```
<script id="uruk-data" type="application/json">{"v":1,"path":…,"csrf":…,
"bindings":{"<name>":{"v":…} | {"pending":1} | {"error":…}, …},
"actions":[…],"exprs":[…]}</script>
<script src="/_uruk/client.js"></script>
```

A `<` in the block is written `\u003c`, so no shown value can close it. A
page needs no executable inline script. The title of a wrapped page is
`URUK_TITLE` (default `Uruk`).

### Actions

`action` exposes a label to the browser under its last name. The exposure
belongs to the route whose handler declared it, and an action is invoked
only from a page of that route.

```
POST /_uruk/action/<name>?__path=<the page's path>
X-Uruk-CSRF: <the session's token from the data block>
Content-Type: application/json   (or application/x-www-form-urlencoded)
```

In order: a session (401), the token (403), an `Origin` that is absent or
this host (403), a known action (404), a route for `__path` (400) that
exposes the action (403). The route's captures are the handler's first
parameters — so a record id comes from the authorized route, never from the
browser. The body carries the remaining arguments: `__args`, a list in the
label's declared order (an explicit call); `__order`, a list of the form's
field names, each also a member of the body; or else the body's members that
do not start with `__`. Their number must be what the label declares beyond
the captures (400). A body that cannot be read is 400. Then the label runs,
contained; a success commits its writes and answers

```
{"ok":true,"changed":<rows>,"html":"<the page re-rendered>"}
```

or `"html":null,"reload":true` when the page cannot be rendered afterwards.
A refusal or a conflict answers its status with the reason and commits
nothing; the browser keeps the draft.

### The browser runtime

`/_uruk/client.js` is served from the extension's asset. It reads the data
block, binds each `data-uruk-ev` (a button with a click action inside a
form becomes `type=button`; a `submit` never navigates; a binding that is
not a list of pairs is not bound and is reported on the console), and sends
an action as the POST above. A form whose fields still hold the values of their last
committed save is not submitted; while a save is pending its buttons are
disabled and the draft stays editable. The answer is applied in place:
spans by expression index and occurrence, bound attributes, and a text
element only while it still holds its committed value — a draft is never
replaced. Elements are never swapped, so listeners survive. A conflict
(409) or a 428 sets the error state and marks the form `data-uruk-error`
and `data-uruk-reload`; the draft is its author's to correct.

For scripts, `window.uruk` is `{ data, path, b(name), $(name), action(name,
args), run(el, action), onChange(fn), apply(doc), refresh() }`: `b` is a
binding's latest value; `$` is the state record `{v, pending, error,
reload}` of a binding or of an action, by name — one namespace, as in the
source, where `$issues` is a binding and `$updateText` an action (a
binding and an exposed action do not share a name); `action` returns a promise
that resolves once the server has committed the change and the page shows
it, `refresh` fetches the page as the server holds it and applies it.

### Configuration and limits

`URUK_ADDR` (default `127.0.0.1`; `*` binds every interface), `URUK_PORT`
(default `8080`), `URUK_USERS`, `URUK_TITLE`, and `URUK_FANOUT_MAX_ITEMS`
(default `1024`) bound the fanout item count. `URUK_CLIENT_MODULE` optionally
names a generated `.client.js` file served at `/_uruk/client-module.js`;
`nk uruk dev` sets it automatically. `URUK_OPERATOR_TOKEN` enables the
`X-Uruk-Operator` inspection/cancellation header. `URUK_JOB_RETENTION_MS`
(default `0`, disabled) optionally deletes terminal jobs, steps and events
older than the configured window. A request's head is at most
64 KiB and its body 8 MiB, by `Content-Length` only (a chunked request is
refused). A handler may show 256 bindings, know 64 records and stage 256
writes; an action takes at most 64 browser arguments. There are at most
1024 routes, 1024 actions and 64 models; a session tracks 64 rows. Every
response carries `Cache-Control: no-store` and
`X-Content-Type-Options: nosniff`. `SIGINT`/`SIGTERM` stop the host and
`serve` returns 0.

**The collector.** Each request runs inside a collector region, during
which no collection starts. The host counts its regions itself: when the
last one closes and the allocation threshold has been crossed, that thread
collects, and the accept loop collects when idle. The store keeps no cell
of the collector's — its values are the host's own memory, copied in on
`write` and out on `read` — so nothing it holds can be swept.

## JavaScript target

`nk --emit-js prog.n [-o out]` emits a self-contained ES5 JavaScript program
instead of C (no cc step). Single input only — no MTU, no directory mode.
`-o` appends `.js` when absent.

**Emission layout**: the shared runtime prelude (`comp/runtime/js/runtime.js`,
embedded by `comp/src/js_prelude.rs` and exported as `RT`), the program's string table (`__STRS`), the machine state
(`rt`, `st`, `iv`), the code-address table (`__NKAD`), one `F_<pc>` function per
dynamic code segment (a segment is the instruction range until the next pc
execution can re-enter: 0, any `'label`-call/goto/fn-reference target, any weave task, or
the entry label), and finally the `__NK_API` handle:

```
__NK_API = { rt, output(), err(), run(env) }
```

`run(env)` runs the whole program (main's local base is restored on return)
and resolves to `{output, err, rc, error?}` — `output`/`err` are the merged
stdout/stderr of the run, `rc` the exit code (0 clean, the value passed to
the FFI `exit` symbol, 1
on a runtime error), and `error` the die message when the run fails. `env`
(all keys optional): `argv` (the program's argv; `argv[0]` is the program
name — when omitted the program sees `["nk"]`, mirroring native, where the
argc is never 0), `stdin` (the text of the input stream; `scan` and the
stdio emulation read a cursor into it), `fs` (an in-memory name → text
file table for the file ops and `fopen`, see Filesystem model). The emitted
tail auto-runs only under node (`require.main === module`), writes the
output to stdout, and on a runtime error writes `nk: <msg>` to stderr and
exits with the run's rc. `module.exports = __NK_API`.

**Op coverage**: every live opcode has a JavaScript implementation (the
`RT` op table in `comp/runtime/js/runtime.js`, 1:1 with the C prelude's set —
core/containers/strings/regex, vector/tensor/matrix ops, iterators,
threads (`spawn`/`chan`/shared-atomic), error containment (`try`/`retry`),
time, file IO, shell ops, FFI, argv, JSON, bloom, compute). The rejected
shapes:

- programs that `export`, and init-threads programs, are codegen errors
  (`exports: not supported by the JavaScript target`, `init threads: not
  supported by the JavaScript target`); `_syscall` dies at runtime with
  `syscalls: not supported by the JavaScript target`; so is an extension op
  without a JS implementation (SPEC "Extensions").
- GPU compute: no Vulkan offload — the emitted program always takes the
  CPU code paths (the `--device` flag is accepted and has no effect, as if
  `--device cpu` were always in force).
- `cap`/`caps` return the fixed unrestricted-CPU values (the capability
  gates are a native-runtime mechanism).

**Weave semantics**: task cycles are rejected at parse time, exactly as
native (`WEAVE: cycle in task DAG`). Non-fanout weaves run the tasks
*sequentially* in deterministic topological order (Kahn, ties broken by
smallest task index); fanout (`N task`) runs the body once per item of
`inputs[0]`, sequentially in item order (the native target runs the items
concurrently). Each task's inputs are resolved before it runs, so results
match the concurrent C execution for the corpus.

**Runtime contract** (mirrors the C target): `print` accumulates into
`rt.out` (merged by `output()`/`run`); a die resolves the run with the
partial output preserved alongside the error message. i64 arithmetic wraps
(BigInt masked to 64 bits); floats are IEEE-754 doubles. `type_of` tag
ids: i:0 f:1 null/addr:2 byte:3 list:7 dict:8 str:9 iter:18 bool:21.
Reading an unassigned shared/local slot yields 0; an `x!` store passes the
value through (local and shared alike, v15.1). Loop
nesting is capped at 64. `for` leaves the first iteration's count-slot
cell (the stale count, or what the first iteration last wrote into it),
as in the inlined C. A while loop leaves the stack as it found it: the
cond's pass-through residual is truncated after every body and left on
the break path, as in C. Non-int index keys read the raw union bits
exactly as the C prelude (float → bits, string → decimal parse,
null/list/dict → 0, code/iter → pointer bits).

**Filesystem model** (`env.fs`): an in-memory name → text table. `fopen`
returns NULL for an unknown name in any mode (including `w`), mirroring
the sandbox filesystem; writes to known names update the table; the file
ops (`read_file`, `write_file`, `mmap`, `file_each_line`,
`file_fold_lines`, `file_split_lines`, …) and
the libc-stdio FFI subset (the glibc symbols `import c"…"` may use, over
`stdin`/`stdout`/`stderr`/`nk_argc`/`nk_argv` and the `env.fs` table) read
and write the same model. `stdin` is the `env.stdin` text, consumed by
a cursor.

**Invalid-*type* operands** — both targets die, but the diagnostic text may
differ (the C runtime's generic `handle is null` vs the JS runtime's per-op
`…: not a list`); `comp/tests/conformance.tsv` tracks this class as
`die-any`. Valid-type failures (out of bounds, division by zero, a missing
key) are byte-identical.

**Shell ops** (`sh`, `shp`, `exec`): need node's `child_process`,
delivered by the host (the `nkNode.cp` parameter of `web/nk.js`) or
an in-scope `require`. Under node they run synchronously (`spawnSync`);
`shp` enqueues the captured stdout lines onto its channel and closes it
on exit. In a browser `sh`/`exec` die (`JavaScript target: shell
requires node`) and `shp` yields an empty closed channel (the native
spawn-fail path). `exec` children inherit the native fds in the C target;
since the parent's std streams are block-buffered, their writes reach the
parent's pipe before the parent's own output — the JS target mirrors that
byte order by queueing the captured child output and prepending it to the
merged `output`/`err` at result time.

**Wasm library API**: the compiler builds for `wasm32-unknown-unknown`
(`cargo build --release --target wasm32-unknown-unknown` in `comp/`) with
`comp/src/wasm_api.rs` exporting a C-ABI: `nk_js_alloc(len)`, `nk_js_free(ptr)`,
`nk_js_compile(src,len) → ptr to [status:u8][payload][NUL]` (status 0 =
emitted JS, 1 = error message), `nk_js_msg_off()`, plus `memory`. The heap
is one stable 16 MiB chunk; its last 128 KiB is the panic-message region.
On this toolchain a Rust panic *aborts* the instance (the prebuilt
`panic_unwind` lacks the unwind strategy, so `catch_unwind` cannot fire):
the panic hook writes the message, NUL-terminated, into the region before
the abort, and the caller must read the region from the dead instance's
still-readable linear memory, then re-instantiate the module.

**`web/` layer**: `web/build.sh` builds the compiler for
`wasm32-unknown-unknown` (`--lib` cdylib), inlines the wasm (base64) into
`web/nk.js`, and bakes the sources of the repo's own example programs into
`web/example.html` — both built in place from the committed templates
`web/nk.wrapper.js` (the `__WASM_B64__` placeholder) and
`web/example.template.html` (the `__EX_SAMPLES__` placeholder). The page is
self-contained, openable from `file://`, and carries a selector over the
baked-in examples.
`web/nk.js` exposes the compiler as a library: `nk.compile(src) →
Promise<Program>`, and `Program.run(env) → Promise<{output, err, rc,
error?}>` — a runnable JS handle of the compiled program (see Runtime
contract, Filesystem model, and Shell ops above).

**Parity gate**: `node web/tests/run_js.cjs` runs the full corpus against
the committed `web/nk.js` bundle with the native `nk` as oracle —
`comp/tests` t01–t39,
all `examples/` (including the single-file GNU transpiler targets and
`text/`), all nine `bench/src` programs, and the `web/tests/*.n`
micro-gates (with `neg_*.n` rejection checks). Each gate compares rc,
stdout, and stderr of a native run and a JS run of the same source,
with per-gate compiler flags, `argv`, `stdin`, and fixture `fs`; bare
epoch timestamp lines are normalized on both sides. Corpus exclusions:
the multi-TU fixtures (`examples/mtu/`, `examples/dirtest/` — the JS
emission is single-input only) and `text/chat.n` (loops forever;
compile-only check). The shell ops run under node in the gate's
environment.

## Totals

222 opcode slots (0..221); **199 live opcodes**. 199 of them have unique
dense glyph codepoints (every live op is glyphed).

## Non-goals

B-tree/trie/skiplist/R-tree/suffix-array index structures (library candidates in
`mods/`); dataframe ops; HTTP clients in core (`use "curl"`); Roaring bitmaps;
generational/incremental/compacting GC; async I/O; object-file linking;
pkg-config probing; hand-written SIMD (autovectorization first); remote weave
executors; MSP/mobile targets.

## C → Nmerkar transpiler (trans/)

`trans/` is a C-subset → Nmerkar transpiler written as a standalone Rust
crate (std-only; modules: lexer, parser, AST, emitter) emitting the text
encoding. Supported subset, libc IMPORT preamble, emission model
(quotation-label control flow, direct calls with fresh per-call frames,
`fr`/`rv` shared-register early-return guards), and the gated
test pathways (system-binary round-trips plus per-operation output gates)
are documented in `trans/README.md`.

## Debugging and profiling

### Error site (always on, both targets)

Every runtime failure carries the source site of the failing instruction:

```
nk: L<line> [label] <message>
```

`<line>` is the 1-based source line; `<label>` the innermost enclosing label. In a
multi-TU program the owning file's stem is prefixed: `nk: <stem>:L<line> [label]
<message>`. Instructions with no source line (macro bodies, container literals,
synthesized `ret` epilogues) fall back to the plain `nk: <message>`. The JavaScript
target formats the same site identically (the message lands in `r.error` /
`Program.run`'s rejected promise); gates compare the reconstructed streams
byte-for-byte.

`dbg` uses the same site builder: `dbg L<line> [<label>]: <value>` on stderr.

### Compiler diagnostics and exit codes

Compile-time errors are structured diagnostics: internally they carry a kind
(user error vs internal invariant), a stage (`lex`, `parse`, `gen`, `gen_js`,
`emit`, `sandbox`, `driver`), a source line when known, and the message. The
CLI prints the bare message to stderr (no panic noise) and exits:

- **1** — user error: bad source, sandbox denial, bad flags, unreadable
  input, output-write or `cc` failure.
- **101** — internal compiler error (a bug in `nk`); the default panic
  report is preserved, and `--compiler-backtrace` / `RUST_BACKTRACE` apply.

`--diag=json` switches the failure report from the human message to a single
JSON line on stderr: `{"kind":"error","stage":"parse","line":3,"message":"…"}`
(`line` omitted when unknown). `nk --emit-js`'s wasm build surface
(`nk_js_compile`) returns the same message text as its error payload. A
compiler unit test (`comp/src/spec_contract.rs`) keeps this document's opcode
totals in lockstep with `comp/src/lex.rs`.

### `--profile` and `--coverage` (native target)

Compile-time cost-center instrumentation: the generated C ticks one counter at the
head of every label body (`if(uf_prof_on)uf_prof_t(i);`). With neither flag the
generated program contains no instrumentation (zero cost). The report is written to
stderr after `main` returns — a program that `die`s exits before the report.

`--profile` (sorted by ns, descending; `%` = share of the total; the `total` row
lasts):

```
--- nk profile ---
label         line   calls            ns     %
spin            14     30            860  46.7
entry            3      1            980  53.3
total                             1840 100.0
```

`ns` accumulates time while the label body was in flight (delta between the
label's entry ticks); `calls` counts entries. One row per label — synthetic
loop/continuation bodies included, under their mangled names. Spawned workers tick
the same global atomics, so the table reflects them only as far as they had run.

`--coverage` (hits per label, source order; uncovered labels show 0):

```
--- nk coverage ---
label         line  hits
entry            3     1
dead            10     0
1 of 2 labels uncovered
```

`--profile --coverage` together prints both tables (profile first). Both flags are
baked into the cache key; they change nothing at the language level.

### All-thread crash dump (`-D`, native target)

The existing `-D` crash dump (failing thread's call stack, locals, shared vars) is
extended with every other live thread:

```
  other threads (best effort):
  thread #1:
    #0  bump (pc=17)
  thread #2: (no call frames)
```

Best effort: the workers run concurrently and their stacks are read without their
locks — a frame can look stale. The shared-vars section is not repeated.

### JavaScript-target boundary

The four debugging ops work on the JS target and are parity-gated.
`--profile`, `--coverage`, and the all-thread dump are **native target only**: the
wasm bundle has no equivalent instrumentation hook, and the JS host heap exposes no
stats to `memstats` (hence its zeros there).

## Capability grammar

One grammar names capabilities everywhere they appear: `.ufs` `allow`/`deny`
lines, package `nk.pkg` declarations, `use` grant clauses, the
`NK_CAP_CEILING` environment variable, and the `cap`/`caps` ops.

```
cap      := name | pattern
name     := "fs.read" | "fs.write" | "proc" | "ffi.use" | "ffi.import"
          | "raw.syscall" | "raw.mem" | "host.argv"
pattern  := name-segment "." "*" | "*"
```

- `prefix.*` matches every capability under the prefix (`fs.*` = fs.read +
  fs.write); bare `*` matches all eight.
- Pseudo-caps `fs.workspace` and `compute` are queryable (`cap` op) but not
  grantable.
- Resolution rules differ by surface: `.ufs` files resolve overlapping
  patterns by specificity (exact > `prefix.*` > `*`, a more specific allow
  beats a deny); `use` grant clauses are plain set algebra
  (`(policy ∪ allow) − deny`, deny subtracts); `NK_CAP_CEILING` is a
  comma-separated allow-list (absent env = no restriction, empty string =
  allow none).

## Sandboxing and capabilities

`nk` compiles unrestricted. `nks` — built by default alongside `nk`
(`cargo build --release` produces both; `NK_SANDBOX_CONFIG=<file.ufs>` at build
time bakes a config into **both** binaries) — always bakes a capability
config: the repo default `comp/sandbox.ufs` unless overridden.

**Capabilities** (gated ops): `fs.read` (read_file, mmap, walk,
file_each_line/fold_lines/split_lines/match_lines), `fs.write` (write_file,
file_emit; mmap needs both), `proc` (shell, shell_stream, execute), `ffi.use`
(`USE "..."`, plus per-module allow/deny), `ffi.import` (`import c"..."`,
`extern`), `raw.syscall` (`_syscall`), `raw.mem` (malloc, free, buffer,
copy_memory, load, store), `host.argv` (argv, has_args, arg_index).
Print/scan, time ops, threads, GPU compute, and all pure compute (including
matrix arithmetic) are always allowed.

**Config format (`.ufs`)** — line-based, `;` comments, `[policy NAME]`
sections; keys `deny`/`allow` (capability patterns; `*` and `prefix.*`
wildcards; a more specific allow beats a deny), `workspace` (fs roots),
`allow-module`/`deny-module`, and `name` (names the top-level policy):

```
deny  proc ffi.import raw.* host.argv
allow fs.read fs.write
workspace .
allow-module m curl

[policy pure]
deny fs.* proc ffi.* raw.* host.argv
```

Default policies baked into `nks`: **pure** (computation only), **data**
(default — sandboxed filesystem, no network, no subprocesses), **web** (adds
HTTPS modules curl/ssl, denies subprocesses/raw FFI), **build** (broader fs
`~ /tmp`, subprocesses, still no raw host access).

**CLI** (both binaries): `--policy NAME` (select among baked policies),
`--sandbox FILE` (tighten with a `.ufs`; repeatable; may only restrict —
denies union, workspace roots and module allowlists intersect; runtime files
cannot define policies), `--workspace DIR` (add/intersect a root),
`--allow CAP[,CAP…]` (v16.2 — a human grant that restores a
policy-denied capability for this invocation, e.g. `nks --allow proc`;
applied after the policy and before `--sandbox` files, so a tightening
config still wins; unknown names are errors listing the valid set), and
`--caps` (print the effective capability report and exit, including any
`--allow` grants).

**Workspace**: when `fs.*` is allowed and a workspace is configured, every
file open resolves via realpath (parent for not-yet-existing write targets)
and must fall under a root, else the program dies with
`sandbox: path '<p>' is outside the workspace roots [...] (policy '<name>')`.
A root of `~` or `~/…` expands to `$HOME` (v16.2 — previously a literal `~`
directory was resolved under the program, blocking every path). Default
roots: the main program's directory and `$TMPDIR/nk`. Best-effort
(realpath prefix check; symlink escapes caught, TOCTOU not).

Denied ops are **compile errors** naming the op, capability, policy, and
remedy.

## Capability discovery: `cap` / `caps`

- `"<name>" cap → 0/1` (opcode 86) — query any capability name above, plus pseudo-caps
  `fs.workspace` (a workspace restriction is active) and `compute` (GPU
  offload permitted). Never sandbox-gated itself.
- `caps → dict` (opcode 87) — `{"policy" ..., "<cap>" 0/1 ..., "fs.workspace" 0/1,
  "workspace" [roots...], "modules" [...|"*"], "device" "auto"}`.
- CLI: `nk --caps` prints the effective report.

## Polymorphic matrices and arithmetic

Matrices are 2-D tensors: `[rows cols] type tensor` builds a zeroed matrix
(tag `matrix`, `type_of` → 20; row-major flat storage, `length` =
rows·cols, `get`/`set` index flat). `[rows cols v0 v1 …] type tensor` builds
one from flat row-major data (len = rows·cols+2). The 1-D tensor form is as
above.

The core arithmetic ops are polymorphic by operand type:

| op | scalar×scalar | array×array / matrix×matrix | array/matrix × scalar | matrix×vector / vector×matrix |
|----|---------------|------------------------------|-----------------------|-------------------------------|
| `mul` | numeric | elementwise (shape-checked) | broadcast | **matmul** / **matvec / vecmat** |
| `add` `sub` `div` | numeric | elementwise (shape-checked) | broadcast | n/a |

Shape/dim mismatches die with the dims in the message. `sum`/`mean`/`min`/
`max` reduce matrices flat; `sqrt` applies elementwise to arrays/tensors.
`transpose` (214): `mat → mat'` (swaps rows/cols; dies on non-matrix).
(v15.1 retired the `scalar_add/sub/mul/div` and `array_add/sub/mul/div`
aliases of the core ops — slots 128–135 — the core ops are themselves
polymorphic over scalar, broadcast, and elementwise forms, and list/bitmap
operands now normalize through the same boundary.) `mul` on two equal-length
1-D arrays is elementwise, **not** a dot product (use `mul` then `sum`).

## GPU compute offloading (Vulkan)

No opt-in flag. When a Vulkan shader toolchain (`glslc` or
`glslangValidator`) is present, the device mode is not `cpu`, and the program
contains at least one GPU-eligible op, the compiler compiles its **static
shader library** (float64 elementwise/broadcast add/sub/mul/div, matmul,
matvec, reductions sum/min/max, sqrt, transpose) to SPIR-V, embeds the blobs
in the generated C (`#define NK_GPU`), and links `-lvulkan`. Kernels are only
ever **launched**, never generated from user code.

**Devices**: default `auto` enumerates Vulkan devices and picks, hardware
first (discrete > integrated > software), the one with the most free VRAM
(`VK_EXT_memory_budget` when available). `--device cpu` compiles GPU code out
entirely. `--device vk<N>` pins a device (descriptive error
listing what exists if unavailable). Zero devices → silent CPU.

**Eligibility & threshold**: eligible ops are add/sub/mul/div (all polymorphic
forms), sqrt, sum/mean/min/max, transpose. A launch happens only when the
element/work count clears `NK_GPU_MIN` (env, default 65536); otherwise the CPU
implementation runs. Any Vulkan failure degrades permanently to CPU — the GPU
is a fast path, never a correctness dependency.

**First-run CPU vs GPU (no autotuning)**: default `auto` never times both
backends and never runs a calibration trial. It uses a **static** estimate of
work vs host-visible transfer vs Vulkan init:

- **matmul** (`mul` on two matrices): offload only when `rows·k·cols`
  FLOPs clear `NK_GPU_MATMUL_MIN` (env, default 400·2²⁰ ≈ 4.2e8, between
  512³ and 768³). Smaller squares (README: N=512) stay on CPU on the first
  run of a fresh binary; N=1024/2048 still go to the GPU.
- **Fused regions / weave-task elementwise**: if Vulkan has not been
  initialized yet, auto additionally requires `NK_GPU_ARITH_MIN` elements
  (default 8M). Black-scholes at N=2M therefore stays CPU on first run;
  `--device vk<N>` still launches.
- Pipelines are created **lazily** (only the kernels a launch actually
  uses). `--device vk<N>` pins GPU and skips the auto estimate.

**Weave-task compilation**: a weave task whose body (after its input binds,
before `ret`) is a straight-line chain of elementwise arithmetic
(add/sub/mul/div/sqrt) over its inputs — every intermediate explicitly bound
with `x!` — is compiled into ONE fused float64 kernel: inputs staged in once,
every op executed on-device, result staged out once. Tasks containing anything
else (tensor construction, control flow, calls, non-eligible ops, shared
reads) decline fusion and run on CPU unchanged. Fused-task output is
bit-identical to the CPU body. Concurrent tasks serialize their GPU work on an
internal mutex. Reference: `comp/tests/t14_task_gpu.n` (black-scholes chain:
~60 per-op launches collapse to 4 fused kernels; 7.3s → 0.42s at N=2M).

**Elementwise region fusion**: the same analysis generalized to plain
code. A maximal straight-line run of eligible instructions (local/shared
reads, local binds, float/int literals, `add/sub/mul/div/sqrt`) anywhere in
the top-level flow is a **fusable region** when every value it produces is an
elementwise function of its input tensors: up to 4 **live-out** locals (read
after the region — intermediate locals never read again stay internal), with
inputs up to 7 total buffers. `array_reduce` over a bound literal-only list
whose body is pure elementwise arithmetic (shared vars allowed) is **unrolled at
compile time** into the region expression — the source keeps its fold shape,
the machine gets one pass. The compiler emits one guarded block at the region
head: first a fused multi-output GPU kernel launch (one stage-in, whole chain
on-device, one stage-out per output), then raw `double` C loops
(restrict pointers, vectorizable — programs build with `cc -O3`), and only if
both decline the original per-op code runs. Declines are static or runtime
(inputs not same-length float64 tensors). Fused division carries an inline
zero-divisor `die`, preserving the per-op semantics exactly; on the GPU the
documented inf/nan divergence applies. Results are bit-identical to the
per-op path through N=128M on this toolchain — same ops, same order, no
reassociation, and output assignments carry `precise` to forbid FMA
contraction — but SPIR-V compilers may still contract fp64 mul+add despite
`precise` (observed ≤2 ulp per element on large chains at N≥256M, visible
only in low-order printed digits). Regions in inlined

**v15 concat/slice fusion**: `a b concat` of two same-length region
expressions fuses as a 2n-wide selector (`pos < n ? a[pos] : b[pos-n]`) and
the both-halves slice idiom (`x 0 n slice` / `x n n 2 mul slice`, where `n`
is a shared scalar) fuses as a position shift — each output element simply
evaluates both halves inline, so the 2n intermediates (the concat vector and
its derivatives) never materialize and never cross the host bus. The slice
scalars are guarded at runtime: the shared bound must equal the input
length and `2n` must fit `int32`, otherwise the region declines to the
per-op path. A literal-list bind (`[ c0 c1 … ] name!`) inside the region is
skipped opaquely so surrounding statements still fuse, and fold-callback
bodies that only the unrolled region references no longer promote their
operands to region outputs.
loops, outlined label bodies, or weave tasks are not analyzed (tasks have
their own fusion). Debug: `NK_DEBUG_REGION=1` prints fused regions;
`NK_DEBUG_REGION2=1` traces declined walks. Reference:
`bench/src/blackscholes/blackscholes.n` (the 19-coefficient polynomial as a
constant-list fold — 120 instructions unroll into one fused loop/kernel).

**Per-op staging pool**: launches stage through one persistent
mapped HOST_VISIBLE buffer (HOST_CACHED + HOST_COHERENT preferred),
suballocated per launch via 256B-aligned offsets and grown on demand — no per-op
`vkAllocateMemory`/`vkMapMemory` churn. Transfers remain synchronous
(upload → dispatch → wait → download). Matmul and fused-region kernels pair
that mapped staging pool with a persistent DEVICE_LOCAL pool; fused weave-task
kernels use the same path. Inputs are
copied to device-local memory before dispatch and outputs are copied back to
staging afterward, so the shader never streams its working set from host
memory over PCIe. If device-local allocation fails, they retain the direct
host-visible fallback.

**Per-op arith threshold**: a *single* add/sub/mul/div moves ~3×n×8
bytes for one op of work — on host-visible staging that loses to the CPU
typed fast path until n is large, so per-op arith offload additionally
requires `NK_GPU_ARITH_MIN` elements (env, default 8M). Matmul on `auto`
uses `NK_GPU_MATMUL_MIN` FLOPs (see first-run estimate above); a pinned
`vk<N>` device still uses `NK_GPU_MIN` so small squares can be forced
onto the GPU. Fused regions and reductions use `NK_GPU_MIN`, with the
auto first-run `NK_GPU_ARITH_MIN` extra floor when Vulkan is not yet up.

**Determinism**: elementwise/broadcast results are bit-identical to the CPU;
reductions and matmul may reassociate (benchmarks compare within tolerance;
`div` on the GPU yields inf/nan for zero divisors where the CPU dies —
documented divergence). Sandboxing: GPU compute is pure compute — allowed
under every policy.

**Backend abstraction**: `comp/src/compute.rs` — `ComputeBackend` trait with
the Vulkan implementation first (CUDA/HIP can sit behind the same interface).
