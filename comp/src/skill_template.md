---
name: nmerkar
description: |
  Use Nmerkar (`nk`) for all inline custom tools — counting lines, transforming data, inspecting files, quick scripts. Nmerkar is based on a managed hidden stack, compiled to C then native via `cc`, designed for LLM-authored scripts (low token count, fast, reliable). Text mode (mnemonic, `.n`) is the default; dense mode (glyph, `.nd`) is experimental, for token-critical one-off scripts. Invoke inline with `nk "<code here>"` (last positional arg is treated as source if no file matches), or pipe stdin with `nk -`.
---

# Nmerkar (nk) Agent Skill

Nmerkar is a dynamically typed, weakly typed language based on a **managed hidden stack**, compiled to C then native via `cc`.
Programs are terse (low token count), fast, and reliable — designed for LLM-authored scripts.
Cells are untyped 64-bit values at runtime — ints, floats, and pointers freely interconvert.
Type inference happens at compile time where possible, but types are not enforced at the language level.

The data stack is an implementation detail. Source code reasons about **named local/shared variables**, **literal constants**, and **the return value of the immediately preceding op**.

> **Maintenance:** When `nk` is updated, regenerate this file with `nk --skill` to refresh the opcode list.

## Inline usage

Run code inline without saving a file:
```
nk '"hello" print'
nk -e '"hello" print'          ; -e/--eval: explicit inline source (main TU)
nk -e 'prog' file2.n           ; inline main TU + extra file TUs behind it
```
Or pipe via stdin with `echo '...' | nk -`

## Encoding

Text is the default encoding. Nmerkar has two encodings:

- **Text** (mnemonic mode, `.n`): human-readable ASCII mnemonics like `add`, `if`, `get`.
  The default — use it for saved programs, shared code, and inline scripts.
- **Dense** (glyph mode, `.nd`): **experimental** single-token emoji glyphs, optimized
  for LLM token efficiency. Opt in only for one-off tools where token count matters.

The compiler auto-detects the encoding per file: any character at or above U+13000 = dense;
otherwise text.

## Quick reference

- Values flow through named variables and op results, not a user-visible stack.
- Comments: `;` to end of line.
- Numbers: self-evaluating. Negative numbers allowed in text mode.
- Strings: `"hello\n"` — escapes: \n \t \r \0 \\ \"
- Variables: `x!` stores (pass-through — the value stays on the stack); a bare `x` is the load. A plain name assigned at a TU's top level declares a **shared variable** (atomic, thread-safe); `x++` / `x+=` increment/accumulate.
- Labels: `name:` defines; a bare `name` is an implicit **fn reference** (a value — store it, pass it to any callback op); `'name` calls it. Labels may declare input parameters: `add2: a! b!` then `3 4 'add2`.
- Control flow: `if` (cond `body`), `if_else` (cond `then` `else`), `while` (`cond` `body`), `for` (`count|coll` `body`) — bodies are fn references; the cond may be a plain value or a fn reference (called per iteration for `while`); `for` iterates a count (the body receives the index) or a list/array/tensor (the body receives each element); `break`/`continue` in loop bodies only.
- Every label body must end with `ret` (returns null when bare; `ret expr` returns the value; `ret a b c` returns a list).
- Container literals: `[1 2 3]` list, `{ "a" 1 }` dict, `[1 2] int array` typed array.
- Entry point: top-level code is the program (labels may be defined before or between main-flow statements — the compiler hoists them behind the main flow); `entry:` marks where execution starts (implicit jump from pc 0); a program with no top-level code enters at the first label.
- Files: `walk` lists files recursively — `root pattern walk` returns sorted full paths of regular files whose basename matches the fnmatch pattern (dirs traversed not returned, symlinked dirs not followed); it needs only `fs.read`, so it works under the default sandbox policy.
- Printing: `print` consumes the top-of-stack value and prints a type-aware, recursive representation. Use `format` to build a formatted string: `x "v=%d" format print`.
- Shell: `shell` takes a command string (`/bin/sh -c`) or a **list of strings** — the list form execs argv directly with no shell and no quoting — and returns **one list**: `[stdout, stderr, status]`. Extract with a positional destructure bind: `["echo" "hi"] shell out# err# status#`, or `"cmd" shell out# _# _#` to keep only stdout.
- Multi-return ops (`shell`, `regex_match`, `next`, `scan`, `try`) return a list; extract slots with the positional destructure binds `a# b# _# c#` (`_#` discards). `try` yields `[result, ok]` — `: body ret try v# ok#` binds both.
- Anonymous functions: `: x! x x mul ret` is a one-line inline fn (a fn cell like any other); `':` applies one immediately with a list argument vector.
- On return, a label/task/callback discards every intermediate value; only the single `ret` value reaches the caller.
- Modules: `use "name"` links -l<name> and loads mods/<name>.ufm manifest.
- FFI: `import c"fn"(arg_types)->ret` declares C functions.

## Reserved words

**Every opcode mnemonic is a reserved identifier.** You cannot use any of them as label names or variable names. The full list is in the opcode list below. For example, `iter:` is illegal because `iter` is an opcode — use a different name like `walk:` or `each:`.

## Common mistakes

**There are NO inline block keywords.** `else` and `then` are NOT opcodes. You cannot write Forth-style `if ... else ... then`. You MUST define separate labels and pass them as fn references (bare names):
```
cond yes if                          ; one-branch
cond then_label else_label if_else   ; two-branch
```
Where `yes:`, `then_label:`, `else_label:` are labels ending with `ret`.

**`eq` is loose equality (`==`).** Ints, floats, and strings compare by value (strings by content), but `"3" eq 3` is `1` and `null eq 0` is `1`. Use `structural_equal`/`structural_not_equal` when the types must match too.

**`split` on text with a trailing separator creates an empty trailing element.** For example `"a\nb\n" "\n" split` produces `["a", "b", ""]`. Filter empties: `lines nonempty filter` where `nonempty: s! s length 0 gt ret`.

**`regex_split` may produce unexpected results.** Prefer `split` (literal separator) which is reliable.

**`add_to` argument order is `dict key amount`.** Not amount-first: `d "x" 5 add_to`.

**`write_file` argument order is `path str`** — path is FIRST, content is SECOND (unlike shell redirection).

**`shell` idiom to keep only stdout:** `"cmd" shell out# _# _#` (binds the stderr and status slots to discards, binds stdout in `out`).

**Use shared variables (a plain name assigned at the top level) for state shared across labels** called via `if`/`for`/`filter`/`file_fold_lines` callbacks. Locals (`x!` stores, bare `x` loads) are scoped to the calling function and may not be visible inside callback labels.

## Container construction

Literals and opcodes both work:

| Construct | Syntax | Notes |
|-----------|--------|-------|
| Empty list | `[]` or `list` | literal is preferred |
| Empty dict | `{}` or `dict` | literal is preferred |
| List | `[1 2 3]` | element expressions net exactly one cell each |
| Dict | `{ "a" 1 "b" 2 }` | alternating key/value; even count required |
| Typed array | `[0 1 2] int array` or `len int array` | type = type id: int=0, float=1, ptr=2, byte=3 |
| Tensor | `[1.0 2.0] float tensor` | same as array |
| String | `"hello\n"` or `_str` | bare quoted strings are preferred |

Containers are references: `append` (and every mutation op) acts in place and returns the same handle — all names bound to a handle see the change (`lst 42 append` is enough; `copy` makes a deep copy)

## Key opcode signatures

Common ops with non-obvious stack signatures:

| Op | Stack effect | Notes |
|----|-------------|-------|
| `shell` | `cmd → [stdout,stderr,status]` | 3 return values as a list; cmd: string via `/bin/sh -c`, or a list of strings = direct argv exec (no shell, no quoting) |
| `print` | `v →` | type-aware recursive representation; top-level strings print raw |
| `format` | `args… fmt → str` | build a formatted string, then `print` it |
| `split` | `str sep → list` | literal separator (empty sep: dies); the source string is left intact |
| `join` | `list sep → str` | |
| `read_file` | `path → str` | whole file |
| `write_file` | `path str →` | create/truncate |
| `walk` | `root pattern → list` | recursive file listing: full paths of regular files whose basename matches (fnmatch), sorted; needs only `fs.read` |
| `array` | `[len_or_list] type → h` | list form copies elements |
| `iter` | `h → it` | create cursor from any collection |
| `next` | `it → [value, more]` | `more`=0 means exhausted (`value` is 0) |
| `collect` | `it → list` | drain iterator into a list |
| `file_fold_lines` | `path init fn → acc` | streaming reduce over file lines; fn is `(acc line → acc)` |
| `file_each_line` | `path fn →` | call fn per line; fn is `(line → )`, stops early if fn returns 0 |
| `for` | `count\|coll body →` | count: the body receives the loop index k; list/array/tensor: the body receives each ELEMENT (length captured at entry) |
| `filter` | `list pred → list'` | pred is `(elem → 0/1)` |
| `array_map` | `arr fn → arr'` | fn is `(elem → elem')` |
| `array_reduce` | `arr init fn → acc` | fn is `(acc elem → acc)` |

## Worked examples

### Count lines in all .rs files (inline, no shell — fs.read only)
```
nk -e '0 total!
count: p! p 0 step file_fold_lines total add total! ret
step: acc! _! acc 1 add ret
"." "*.rs" walk count for total print ret'
```

### file_fold_lines to count lines in a file
```
"data.txt" 0 step file_fold_lines "lines: %d" format print ret
step: acc! _!
  acc 1 add ret
```

### for loop (count form and collection form)
```
5 body for "done" print ret
body:
  i! i "%d" format print ret

[10 20 30] sumeach for t print ret   ; iterates ELEMENTS: 60 (0 t! declares t)
sumeach: v! t v add t! ret 0
```

### Sum a list of numbers
```
[10 20 30] int array 0 addup array_reduce "sum: %d" format print ret
addup: a! v!
  a v add ret
```

### Double every element in an array
```
5 int array nums!
nums dbl array_map nums!
consume
nums 0 get "first: %d" format print ret
dbl: v!
  v 2 mul ret
```

### Keep elements greater than 3
```
0 10 range big filter length "kept: %d" format print ret
big: v!
  v 3 gt ret
```

### Count lines matching a pattern in a file
```
"log.txt" 0 count_err file_fold_lines "errors: %d" format print ret
count_err: acc! line!
  line "ERROR" starts_with acc add ret
```

### Transform a list of strings to uppercase
```
list "hello" append "world" append iter ucase iter_map collect "\n" join print ret
ucase: v!
  v uppercase ret
```

## Best practices

- Prefer named variables over chaining more than two ops in a row.
- Use locals (`x!` stores, bare `x` loads) for function-scoped state, shared variables (top-level plain-name assignment) for shared state.
- Prefer structured ops (`filter`, `sort`, `array_map`, `array_reduce`) over manual loops.
- Use `read_file`/`write_file` for file I/O, `shell` for shell commands, `parse_json`/`to_json` for structured data.
- Text mode is the default for everything; dense mode is experimental — opt in only for token-critical one-off scripts.
- Test with: `nk program.n` (compiles, caches, and runs in one step).

## Opcode list ({count} live opcodes)

{op_list}
