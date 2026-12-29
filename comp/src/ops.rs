//! ops.rs — the op registry: one row per opcode slot.
//!
//! Everything the compiler knows about an op beyond its name and glyph
//! (which live in `lex.rs`) is here — its runtime helper, fixed stack
//! effect, capability gate, callback convention, strictness taint, and
//! JS-target support — so adding an op is one row plus its two runtime
//! implementations instead of edits in seven files. The lookup functions
//! below are the single source for the passes (`parse.rs`), the sandbox
//! (`sandbox.rs`), the JS backend (`gen_js.rs`), and `nk --skill`.
//!
//! Rows are indexed by slot, parallel to `lex::OP_NAMES`; `HELPERS` is the
//! reverse index (sorted, binary-searched) and `INTERNAL` holds helpers
//! that exist in the runtimes but have no source-level slot.

/// What the compiler knows about one op.
pub struct OpDef {
    /// Runtime helper in the C prelude and the JS `RT` table (`op_add`);
    /// "" for structured and directive ops that never become `Ins::Simple`.
    pub helper: &'static str,
    /// Fixed `(pops, pushes)` when statically known. `None` = dynamic —
    /// the arity walk poisons the depth conservatively.
    pub effect: Option<(i64, i64)>,
    /// Capability a sandbox must grant for the op to compile.
    pub caps: Option<&'static str>,
    /// Quoting ops: `(total operand pops, callback slots)`. Each slot is
    /// `(index from the stack top at the op, cells pushed on callback entry)`;
    /// index 0 is the topmost operand, pushes `-1` a fresh empty stack.
    pub callback: Option<(i64, &'static [(usize, i64)])>,
    /// User-facing name for arity diagnostics (`filter`, not `op_filter`).
    pub callback_name: Option<&'static str>,
    /// Coerces operands implicitly (participates in strict/loose taint).
    pub coercing: bool,
    /// Invokes a quoted label with operand-derived values.
    pub callback_op: bool,
    /// Implemented by the JavaScript target's runtime.
    pub js: bool,
    /// One-line stack signature for `nk --skill` ("" = none).
    pub usage: &'static str,
}

impl OpDef {
    pub const EMPTY: OpDef = OpDef {
        helper: "",
        effect: None,
        caps: None,
        callback: None,
        callback_name: None,
        coercing: false,
        callback_op: false,
        js: false,
        usage: "",
    };
}

/// One row per slot, in slot order (`~NN` slots are retired and empty).
pub static OPS: [OpDef; 222] = [
    OpDef { usage: "→ v | immediate follows", ..OpDef::EMPTY }, // 0 LIT
    OpDef { helper: "op_walk", effect: Some((2, 1)), caps: Some("fs.read"), js: true, usage: "root pattern → list | recursive fnmatch listing (sorted full paths)", ..OpDef::EMPTY }, // 1 WALK
    OpDef { usage: "retired in v12", ..OpDef::EMPTY },
    OpDef { usage: "retired in v12", ..OpDef::EMPTY },
    OpDef { usage: "retired in v12", ..OpDef::EMPTY },
    OpDef { usage: "retired in v12", ..OpDef::EMPTY },
    OpDef { helper: "op_add", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a+b", ..OpDef::EMPTY }, // 6 ADD
    OpDef { helper: "op_sub", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a-b", ..OpDef::EMPTY }, // 7 SUB
    OpDef { helper: "op_mul", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a*b", ..OpDef::EMPTY }, // 8 MUL
    OpDef { helper: "op_and", effect: Some((2, 1)), js: true, usage: "a b → a&b", ..OpDef::EMPTY }, // 9 AND
    OpDef { helper: "op_shr", effect: Some((2, 1)), js: true, usage: "a b → logical a>>b | ints only", ..OpDef::EMPTY }, // 10 SHR
    OpDef { helper: "op_inc", effect: Some((1, 1)), coercing: true, js: true, usage: "a → a+1", ..OpDef::EMPTY }, // 11 INC
    OpDef { helper: "op_dec", effect: Some((1, 1)), coercing: true, js: true, usage: "a → a-1", ..OpDef::EMPTY }, // 12 DEC
    OpDef { helper: "op_pow", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a^b | C/Python pow", ..OpDef::EMPTY }, // 13 POW
    OpDef { helper: "op_sqrt", effect: Some((1, 1)), coercing: true, js: true, usage: "a → √a", ..OpDef::EMPTY }, // 14 SQRT
    OpDef { helper: "op_lte", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → 0/1 | a<=b", ..OpDef::EMPTY }, // 15 LTE
    OpDef { usage: "count|coll fn → | count: body receives index k; list/array/tensor: body receives each element", ..OpDef::EMPTY }, // 16 FOR
    OpDef { usage: "'label | call subroutine", ..OpDef::EMPTY }, // 17 CALL
    OpDef { usage: "→ | return from call", ..OpDef::EMPTY }, // 18 RET
    OpDef { helper: "op_obj", js: true, usage: "→ h | type immediate (struct id)", ..OpDef::EMPTY }, // 19 OBJ
    OpDef { helper: "op_get", effect: Some((2, 1)), js: true, usage: "h k → v | polymorphic container get", ..OpDef::EMPTY }, // 20 GET
    OpDef { helper: "op_set", effect: Some((3, 0)), js: true, usage: "h k v → | polymorphic container set", ..OpDef::EMPTY }, // 21 SET
    OpDef { helper: "op_gte", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → 0/1 | a>=b", ..OpDef::EMPTY }, // 22 GTE
    OpDef { helper: "op_arr", effect: Some((2, 1)), coercing: true, js: true, usage: "len type → h | type: int=0 float=1 ptr=2 byte=3", ..OpDef::EMPTY }, // 23 ARR
    OpDef { helper: "op_shutdown", effect: Some((0, 0)), js: true, usage: "→ | graceful weave shutdown (drains and exits)", ..OpDef::EMPTY }, // 24 SHUTDOWN
    OpDef::EMPTY,
    OpDef { helper: "op_clone", effect: Some((1, 1)), js: true, usage: "h → h' | deep copy", ..OpDef::EMPTY }, // 26 CLONE
    OpDef { helper: "op_cast", effect: Some((2, 1)), js: true, usage: "h type → h | checked downcast", ..OpDef::EMPTY }, // 27 CAST
    OpDef { usage: "(directive) | macro name { body }", ..OpDef::EMPTY }, // 28 MACRO
    OpDef { helper: "op_tensor", effect: Some((2, 1)), coercing: true, js: true, usage: "len type → h", ..OpDef::EMPTY }, // 29 TENSOR
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef { usage: "value → value | x! store (pass-through)", ..OpDef::EMPTY }, // 33 SETV
    OpDef { usage: "→ value | bare x load local/shared", ..OpDef::EMPTY }, // 34 GETV
    OpDef { usage: "→ h | string literal", ..OpDef::EMPTY }, // 35 STR
    OpDef { helper: "op_cat", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → h | concat (str/arr/list)", ..OpDef::EMPTY }, // 36 CAT
    // FMT has no fixed effect on purpose: the pop count is 1 + the number
    // of directives in the format string (a runtime value), so the arity
    // walk poisons it. The strictness pass recovers the static shape when
    // the fmt operand is a string literal (front/strict.rs mirrors the
    // runtimes' `uf_count`/`fmtCount` directive rule).
    OpDef { helper: "op_fmt", coercing: true, js: true, usage: "args… fmt → h | format string", ..OpDef::EMPTY }, // 37 FMT
    OpDef { helper: "op_buf", effect: Some((1, 1)), caps: Some("raw.mem"), js: true, usage: "size → ptr | raw untracked buffer", ..OpDef::EMPTY }, // 38 BUF
    OpDef::EMPTY,
    OpDef { helper: "op_bufcopy", effect: Some((3, 0)), caps: Some("raw.mem"), js: true, usage: "dst src n → | memory copy", ..OpDef::EMPTY }, // 40 BUFCOPY
    OpDef { helper: "op_apply", effect: Some((2, 1)), js: true, usage: "list fn → r | spread list as args and call the fn cell", ..OpDef::EMPTY }, // 41 FNAPPLY
    OpDef { helper: "op_loadx", effect: Some((1, 1)), caps: Some("raw.mem"), js: true, usage: "addr → value | raw memory read", ..OpDef::EMPTY }, // 42 LOADX
    OpDef { helper: "op_storex", effect: Some((3, 0)), caps: Some("raw.mem"), js: true, usage: "value addr → | raw memory write", ..OpDef::EMPTY }, // 43 STOREX
    OpDef { helper: "op_sizeof", effect: Some((1, 1)), js: true, usage: "type → n", ..OpDef::EMPTY }, // 44 SIZEOF
    OpDef { usage: "→ n | compile-time Struct.field", ..OpDef::EMPTY }, // 45 OFFSET
    OpDef { usage: "(directive) | struct Name { field:type … }", ..OpDef::EMPTY }, // 46 STRUCT
    OpDef { helper: "op_malloc", effect: Some((1, 1)), caps: Some("raw.mem"), js: true, usage: "size → ptr | raw untracked", ..OpDef::EMPTY }, // 47 MALLOC
    OpDef { helper: "op_free", effect: Some((1, 0)), caps: Some("raw.mem"), js: true, usage: "ptr → | raw only, never GC handles", ..OpDef::EMPTY }, // 48 FREE
    OpDef { usage: "args… num → ret | syscall by number", ..OpDef::EMPTY }, // 49 SYS
    OpDef { helper: "op_gc", js: true, usage: "→ | force full mark-sweep", ..OpDef::EMPTY }, // 50 GC
    OpDef { usage: "(directive) | import c\"fn\"(types)->ret", ..OpDef::EMPTY }, // 51 IMPORT
    OpDef { usage: "(directive) | export \"name\" before label", ..OpDef::EMPTY }, // 52 EXPORT
    OpDef { usage: "→ address | extern \"symbol\"", ..OpDef::EMPTY }, // 53 EXTERN
    OpDef { helper: "op_print", effect: Some((1, 0)), js: true, usage: "v → | type-aware print", ..OpDef::EMPTY }, // 54 PRINT
    OpDef { helper: "op_scan", effect: Some((1, 1)), js: true, usage: "fmt → values… count | fscanf", ..OpDef::EMPTY }, // 55 SCAN
    OpDef { helper: "op_dict", effect: Some((0, 1)), js: true, usage: "→ h | empty hash map", ..OpDef::EMPTY }, // 56 DICT
    OpDef { usage: "end weave..save → weave value (the Weave struct)", ..OpDef::EMPTY }, // 57 WSAVE
    OpDef { helper: "op_weave_run", effect: Some((1, 1)), js: true, usage: "tasks-dict → results-dict | execute a weave value's DAG (dependency order)", ..OpDef::EMPTY }, // 58 WRUN_DYN
    OpDef { helper: "op_wchk", effect: Some((1, 1)), js: true, usage: "tasks-dict → order | validate a weave value's DAG, return the schedule", ..OpDef::EMPTY }, // 59 WCHK
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef { helper: "op_list", effect: Some((0, 1)), js: true, usage: "→ h | empty growable list", ..OpDef::EMPTY }, // 62 LIST
    OpDef { helper: "op_push", effect: Some((2, 1)), js: true, usage: "h v → h | append to list in place", ..OpDef::EMPTY }, // 63 PUSH
    OpDef { helper: "op_lpop", effect: Some((1, 1)), js: true, usage: "h → v | remove and return the last element", ..OpDef::EMPTY }, // 64 POP
    OpDef { helper: "op_chan", effect: Some((1, 1)), js: true, usage: "cap → h | bounded MPSC ring", ..OpDef::EMPTY }, // 65 CHAN
    OpDef { helper: "op_enq", effect: Some((2, 0)), js: true, usage: "h v → | enqueue (blocks if full)", ..OpDef::EMPTY }, // 66 ENQ
    OpDef { helper: "op_deq", effect: Some((1, 1)), js: true, usage: "h → v | dequeue (blocks if empty)", ..OpDef::EMPTY }, // 67 DEQ
    OpDef { helper: "op_close", effect: Some((1, 0)), js: true, usage: "h → | close channel", ..OpDef::EMPTY }, // 68 CLOSE
    OpDef { helper: "op_atom", effect: Some((1, 1)), js: true, usage: "v → h | atomic i64 cell", ..OpDef::EMPTY }, // 69 ATOM
    OpDef { helper: "op_aget", effect: Some((1, 1)), js: true, usage: "h → v | atomic load", ..OpDef::EMPTY }, // 70 AGET
    OpDef { helper: "op_aset", effect: Some((2, 0)), js: true, usage: "h v → | atomic store", ..OpDef::EMPTY }, // 71 ASET
    OpDef { helper: "op_aadd", effect: Some((2, 0)), js: true, usage: "h n → old | atomic fetch-add", ..OpDef::EMPTY }, // 72 AADD
    OpDef { helper: "op_cas", effect: Some((3, 1)), js: true, usage: "h old new → 0/1 | compare-and-swap", ..OpDef::EMPTY }, // 73 CAS
    OpDef { helper: "op_typeof", effect: Some((1, 1)), js: true, usage: "h → tag | runtime type tag", ..OpDef::EMPTY }, // 74 TYPEOF
    OpDef { helper: "op_len", effect: Some((1, 1)), js: true, usage: "h → n | generalized length", ..OpDef::EMPTY }, // 75 LEN
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef { usage: "(directive) | use \"name\" link + manifest", ..OpDef::EMPTY }, // 78 USE
    OpDef { usage: "(directive) | mod \"name\" TU name", ..OpDef::EMPTY }, // 79 MOD
    OpDef { usage: "(directive) | export next label globally", ..OpDef::EMPTY }, // 80 PUB
    OpDef { usage: "(directive) | begin task scope (block-level labels are tasks)", ..OpDef::EMPTY }, // 81 WEAVE
    OpDef::EMPTY,
    OpDef { helper: "op_drop", effect: Some((1, 0)), js: true, usage: "v → | consume the top value (text-only, v15.1)", ..OpDef::EMPTY }, // 83 CONSUME
    OpDef { usage: "(directive) | schedule DAG, wait, publish", ..OpDef::EMPTY }, // 84 WRUN
    OpDef { helper: "op_sh", effect: Some((1, 3)), caps: Some("proc"), js: true, usage: "cmd → stdout stderr status | /bin/sh -c", ..OpDef::EMPTY }, // 85 SH
    OpDef { helper: "op_cap", effect: Some((1, 1)), js: true, usage: "name → 0/1 | sandbox capability query (fs.read, proc, compute, ...)", ..OpDef::EMPTY }, // 86 CAP
    OpDef { helper: "op_caps", effect: Some((0, 1)), js: true, usage: "→ dict | full capability report (policy, caps, workspace, modules, device)", ..OpDef::EMPTY }, // 87 CAPS
    OpDef { helper: "op_shp", effect: Some((1, 1)), caps: Some("proc"), js: true, usage: "cmd → chan | stream stdout line-by-line", ..OpDef::EMPTY }, // 88 SHP
    OpDef { helper: "op_exec", effect: Some((1, 1)), caps: Some("proc"), js: true, usage: "list → status | no shell, argv list", ..OpDef::EMPTY }, // 89 EXEC
    OpDef { helper: "op_match", coercing: true, js: true, usage: "str pat → list found | regex, group strings", ..OpDef::EMPTY }, // 90 MATCH
    OpDef { helper: "op_replace", effect: Some((3, 1)), coercing: true, js: true, usage: "str pat repl → str' | regex replace all", ..OpDef::EMPTY }, // 91 REPLACE
    OpDef { helper: "op_rsplit", effect: Some((2, 1)), coercing: true, js: true, usage: "str pat → list | regex split", ..OpDef::EMPTY }, // 92 RSPLIT
    OpDef { helper: "op_glob", effect: Some((2, 1)), coercing: true, js: true, usage: "str pat → 0/1 | fnmatch-style", ..OpDef::EMPTY }, // 93 GLOB
    OpDef { helper: "op_split", effect: Some((2, 1)), coercing: true, js: true, usage: "str sep → list | literal separator", ..OpDef::EMPTY }, // 94 SPLIT
    OpDef { helper: "op_join", effect: Some((2, 1)), coercing: true, js: true, usage: "list sep → str", ..OpDef::EMPTY }, // 95 JOIN
    OpDef { helper: "op_slice", effect: Some((3, 1)), coercing: true, js: true, usage: "seq a b → seq' | Python slice", ..OpDef::EMPTY }, // 96 SLICE
    OpDef { helper: "op_find", effect: Some((2, 1)), coercing: true, js: true, usage: "str sub → idx | -1 on miss", ..OpDef::EMPTY }, // 97 FIND
    OpDef { helper: "op_repl", effect: Some((3, 1)), coercing: true, js: true, usage: "str old new → str' | literal replace all", ..OpDef::EMPTY }, // 98 REPL
    OpDef { helper: "op_trim", effect: Some((1, 1)), coercing: true, js: true, usage: "str → str' | strip whitespace", ..OpDef::EMPTY }, // 99 TRIM
    OpDef { helper: "op_up", effect: Some((1, 1)), coercing: true, js: true, usage: "str → str' | ASCII uppercase", ..OpDef::EMPTY }, // 100 UP
    OpDef { helper: "op_down", effect: Some((1, 1)), coercing: true, js: true, usage: "str → str' | ASCII lowercase", ..OpDef::EMPTY }, // 101 DOWN
    OpDef { helper: "op_starts", effect: Some((2, 1)), coercing: true, js: true, usage: "str affix → 0/1", ..OpDef::EMPTY }, // 102 STARTS
    OpDef { helper: "op_ends", effect: Some((2, 1)), coercing: true, js: true, usage: "str affix → 0/1", ..OpDef::EMPTY }, // 103 ENDS
    OpDef { helper: "op_div", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a/b | int truncates; b=0 dies", ..OpDef::EMPTY }, // 104 DIV
    OpDef { helper: "op_rem", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → a%b | C remainder; b=0 dies", ..OpDef::EMPTY }, // 105 REM
    OpDef { helper: "op_eq", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → 0/1 | numeric or string", ..OpDef::EMPTY }, // 106 EQ
    OpDef { helper: "op_lt", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → 0/1 | numeric or lexicographic", ..OpDef::EMPTY }, // 107 LT
    OpDef { helper: "op_gt", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → 0/1", ..OpDef::EMPTY }, // 108 GT
    OpDef { helper: "op_not", effect: Some((1, 1)), coercing: true, js: true, usage: "a → 0/1 | 1 if a==0", ..OpDef::EMPTY }, // 109 NOT
    OpDef { helper: "op_or", effect: Some((2, 1)), js: true, usage: "a b → a|b | ints only", ..OpDef::EMPTY }, // 110 OR
    OpDef { helper: "op_xor", effect: Some((2, 1)), js: true, usage: "a b → a^b | ints only", ..OpDef::EMPTY }, // 111 XOR
    OpDef { helper: "op_shl", effect: Some((2, 1)), js: true, usage: "a b → a<<b | ints only", ..OpDef::EMPTY }, // 112 SHL
    OpDef { helper: "op_bnot", effect: Some((1, 1)), js: true, usage: "a → ~a | ints only", ..OpDef::EMPTY }, // 113 BNOT
    OpDef { usage: "cond body_fn → | call body if cond nonzero", ..OpDef::EMPTY }, // 114 IF
    OpDef { usage: "cond then_fn else_fn →", ..OpDef::EMPTY }, // 115 IFELSE
    OpDef { usage: "cond_fn body_fn → | loop until cond=0", ..OpDef::EMPTY }, // 116 WHILE
    OpDef { usage: "→ | exit nearest loop", ..OpDef::EMPTY }, // 117 BREAK
    OpDef { usage: "→ | next iteration of nearest loop", ..OpDef::EMPTY }, // 118 CONT
    OpDef { helper: "op_getq", effect: Some((2, 1)), js: true, usage: "h k → v_or_0 | never dies on absence", ..OpDef::EMPTY }, // 119 GETQ
    OpDef { helper: "op_has", effect: Some((2, 1)), js: true, usage: "h k → 0/1 | membership", ..OpDef::EMPTY }, // 120 HAS
    OpDef { helper: "op_orelse", effect: Some((2, 1)), coercing: true, js: true, usage: "a b → c | a if truthy else b", ..OpDef::EMPTY }, // 121 ORELSE
    OpDef { helper: "op_keys", effect: Some((1, 1)), js: true, usage: "h → list | dict keys or obj fields", ..OpDef::EMPTY }, // 122 KEYS
    OpDef { helper: "op_range", effect: Some((2, 1)), js: true, usage: "start stop → list | ints [start, stop)", ..OpDef::EMPTY }, // 123 RANGE
    OpDef { helper: "op_sort", effect: Some((1, 1)), js: true, usage: "seq → seq' | stable sort", ..OpDef::EMPTY }, // 124 SORT
    OpDef { helper: "op_filter", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("filter"), callback_op: true, js: true, usage: "list pred_fn → list' | keep where pred truthy", ..OpDef::EMPTY }, // 125 FILTER
    OpDef { helper: "op_some", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("any"), callback_op: true, js: true, usage: "list pred_fn → 0/1 | any element passes", ..OpDef::EMPTY }, // 126 SOME
    OpDef { helper: "op_every", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("all"), callback_op: true, js: true, usage: "list pred_fn → 0/1 | all elements pass", ..OpDef::EMPTY }, // 127 EVERY
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef::EMPTY,
    OpDef { helper: "op_vemax", effect: Some((2, 1)), coercing: true, js: true, usage: "arr arr → arr' | elementwise max", ..OpDef::EMPTY }, // 136 VEMAX
    OpDef { helper: "op_veq", effect: Some((2, 1)), coercing: true, js: true, usage: "arr scalar → bitmap", ..OpDef::EMPTY }, // 137 VEQ
    OpDef { helper: "op_vlt", effect: Some((2, 1)), coercing: true, js: true, usage: "arr scalar → bitmap", ..OpDef::EMPTY }, // 138 VLT
    OpDef { helper: "op_vgt", effect: Some((2, 1)), coercing: true, js: true, usage: "arr scalar → bitmap", ..OpDef::EMPTY }, // 139 VGT
    OpDef { helper: "op_vge", effect: Some((2, 1)), coercing: true, js: true, usage: "arr scalar → bitmap", ..OpDef::EMPTY }, // 140 VGE
    OpDef { helper: "op_vle", effect: Some((2, 1)), coercing: true, js: true, usage: "arr scalar → bitmap", ..OpDef::EMPTY }, // 141 VLE
    OpDef { helper: "op_vand", effect: Some((2, 1)), coercing: true, js: true, usage: "bm bm → bm' | bitmap and", ..OpDef::EMPTY }, // 142 VAND
    OpDef { helper: "op_vor", effect: Some((2, 1)), coercing: true, js: true, usage: "bm bm → bm' | bitmap or", ..OpDef::EMPTY }, // 143 VOR
    OpDef { helper: "op_vnot", effect: Some((1, 1)), coercing: true, js: true, usage: "bm → bm' | bitmap not", ..OpDef::EMPTY }, // 144 VNOT
    OpDef { helper: "op_vcount", effect: Some((1, 1)), coercing: true, js: true, usage: "bm → n | popcount", ..OpDef::EMPTY }, // 145 VCOUNT
    OpDef { helper: "op_vgather", effect: Some((2, 1)), coercing: true, js: true, usage: "arr bm → arr' | keep set-bit elements", ..OpDef::EMPTY }, // 146 VGATHER
    OpDef { helper: "op_vsum", effect: Some((1, 1)), coercing: true, js: true, usage: "arr → scalar | empty → 0", ..OpDef::EMPTY }, // 147 VSUM
    OpDef { helper: "op_vmean", effect: Some((1, 1)), coercing: true, js: true, usage: "arr → f64 | empty dies", ..OpDef::EMPTY }, // 148 VMEAN
    OpDef { helper: "op_vmin", effect: Some((1, 1)), coercing: true, js: true, usage: "arr → scalar | empty dies", ..OpDef::EMPTY }, // 149 VMIN
    OpDef { helper: "op_vmax", effect: Some((1, 1)), coercing: true, js: true, usage: "arr → scalar | empty dies", ..OpDef::EMPTY }, // 150 VMAX
    OpDef::EMPTY,
    OpDef { helper: "op_del", effect: Some((2, 0)), js: true, usage: "h k → | remove (dict: tombstone)", ..OpDef::EMPTY }, // 152 DEL
    OpDef { helper: "op_vmap", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("array_map"), coercing: true, callback_op: true, js: true, usage: "arr fn → arr' | elementwise fn", ..OpDef::EMPTY }, // 153 VMAP
    OpDef { helper: "op_vfold", effect: Some((3, 1)), callback: Some((3, &[(0, 2)])), callback_name: Some("array_reduce"), coercing: true, callback_op: true, js: true, usage: "arr init fn → acc | reduction", ..OpDef::EMPTY }, // 154 VFOLD
    OpDef { helper: "op_now", effect: Some((0, 1)), js: true, usage: "→ t | CLOCK_REALTIME nanos", ..OpDef::EMPTY }, // 155 NOW
    OpDef { helper: "op_time", effect: Some((2, 1)), js: true, usage: "str fmt → t | \"unix\" or strptime", ..OpDef::EMPTY }, // 156 TIME
    OpDef { helper: "op_timef", effect: Some((2, 1)), js: true, usage: "t fmt → str | \"unix\" or strftime", ..OpDef::EMPTY }, // 157 TIMEF
    OpDef { helper: "op_bloom", effect: Some((1, 1)), js: true, usage: "n → h | bloom filter", ..OpDef::EMPTY }, // 158 BLOOM
    OpDef { helper: "op_badd", effect: Some((2, 0)), js: true, usage: "h v → | add to bloom", ..OpDef::EMPTY }, // 159 BADD
    OpDef { helper: "op_btest", effect: Some((2, 1)), js: true, usage: "h v → 0/1 | 1=maybe, 0=definitely not", ..OpDef::EMPTY }, // 160 BTEST
    OpDef { helper: "op_slurp", effect: Some((1, 1)), caps: Some("fs.read"), js: true, usage: "path → str | whole file", ..OpDef::EMPTY }, // 161 SLURP
    OpDef { helper: "op_spit", effect: Some((2, 0)), caps: Some("fs.write"), js: true, usage: "path str → | create/truncate", ..OpDef::EMPTY }, // 162 SPIT
    OpDef { helper: "op_argv", effect: Some((0, 1)), caps: Some("host.argv"), js: true, usage: "→ list | program argv as strings", ..OpDef::EMPTY }, // 163 ARGV
    OpDef { helper: "op_group", callback: Some((2, &[(0, 1)])), callback_name: Some("group_by"), callback_op: true, js: true, usage: "list fn → dict | group by key fn", ..OpDef::EMPTY }, // 164 GROUP
    OpDef { helper: "op_agg", callback: Some((2, &[(0, 1)])), callback_name: Some("aggregate"), callback_op: true, js: true, usage: "dict fn → dict' | aggregate groups", ..OpDef::EMPTY }, // 165 AGG
    OpDef { helper: "op_unique", effect: Some((1, 1)), js: true, usage: "list → list' | dedup, first-occurrence order", ..OpDef::EMPTY }, // 166 UNIQUE
    OpDef { helper: "op_flat", effect: Some((1, 1)), js: true, usage: "list → list' | flatten one level", ..OpDef::EMPTY }, // 167 FLAT
    OpDef { helper: "op_chunk", effect: Some((2, 1)), js: true, usage: "seq size → list | split into pieces", ..OpDef::EMPTY }, // 168 CHUNK
    OpDef { helper: "op_vargsort", effect: Some((1, 1)), coercing: true, js: true, usage: "arr → idx_arr | indices that sort", ..OpDef::EMPTY }, // 169 VARGSORT
    OpDef { helper: "op_vsearchsorted", effect: Some((2, 1)), coercing: true, js: true, usage: "sorted_arr val → idx | binary search", ..OpDef::EMPTY }, // 170 VSEARCHSORTED
    OpDef { helper: "op_vwhere", effect: Some((2, 1)), coercing: true, js: true, usage: "arr arr bm → arr' | blend by bitmap", ..OpDef::EMPTY }, // 171 VWHERE
    OpDef { helper: "op_mmap", effect: Some((1, 1)), caps: Some("fs.mmap"), js: true, usage: "path → str | read-only zero-copy", ..OpDef::EMPTY }, // 172 MMAP
    OpDef { helper: "op_feach", effect: Some((2, 0)), caps: Some("fs.read"), callback: Some((2, &[(0, 1)])), callback_name: Some("file_each_line"), callback_op: true, js: true, usage: "path fn → | call fn per line, early stop", ..OpDef::EMPTY }, // 173 FEACH
    OpDef { helper: "op_ffold", effect: Some((3, 1)), caps: Some("fs.read"), callback: Some((3, &[(0, 2)])), callback_name: Some("file_fold_lines"), callback_op: true, js: true, usage: "path init fn → acc | streaming reduce lines", ..OpDef::EMPTY }, // 174 FFOLD
    OpDef { helper: "op_fsplit", effect: Some((4, 1)), caps: Some("fs.read"), callback: Some((4, &[(0, 2)])), callback_name: Some("file_split_lines"), callback_op: true, js: true, usage: "path sep init fn → acc | streaming split", ..OpDef::EMPTY }, // 175 FSPLIT
    OpDef { helper: "op_fget", effect: Some((1, 1)), js: true, usage: "field_idx → str | zero-copy field view", ..OpDef::EMPTY }, // 176 FGET
    OpDef { helper: "op_fatoi", effect: Some((1, 1)), js: true, usage: "field_idx → int | parse field, no alloc", ..OpDef::EMPTY }, // 177 FATOI
    OpDef { helper: "op_fatof", effect: Some((1, 1)), js: true, usage: "field_idx → float | parse field, no alloc", ..OpDef::EMPTY }, // 178 FATOF
    OpDef { helper: "op_fsget", effect: Some((2, 1)), js: true, usage: "field_idx off len → str | field substring", ..OpDef::EMPTY }, // 179 FSGET
    OpDef { helper: "op_fbyte", effect: Some((1, 1)), js: true, usage: "field_idx off → int | single byte from field", ..OpDef::EMPTY }, // 180 FBYTE
    OpDef { helper: "op_fmatch", caps: Some("fs.read"), js: true, usage: "path pat → chan | stream regex-matching lines", ..OpDef::EMPTY }, // 181 FMATCH
    OpDef { helper: "op_bfs", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("bfs"), callback_op: true, js: true, usage: "start fn → list | breadth-first visit", ..OpDef::EMPTY }, // 182 BFS
    OpDef { helper: "op_dfs", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("dfs"), callback_op: true, js: true, usage: "start fn → list | depth-first pre-order", ..OpDef::EMPTY }, // 183 DFS
    OpDef { helper: "op_wfind", effect: Some((3, 1)), callback: Some((3, &[(0, 1), (1, 1)])), callback_name: Some("find_first"), callback_op: true, js: true, usage: "start fn pred_fn → v_or_0 | BFS early exit", ..OpDef::EMPTY }, // 184 WFIND
    OpDef { helper: "op_vget", effect: Some((2, 1)), js: true, usage: "h idx → v | direct typed array read", ..OpDef::EMPTY }, // 185 VGET
    OpDef { helper: "op_vset", effect: Some((3, 0)), js: true, usage: "h idx v → | direct typed array write", ..OpDef::EMPTY }, // 186 VSET
    OpDef { helper: "op_addto", effect: Some((3, 0)), coercing: true, js: true, usage: "dict key amount → | dict[key] += amount", ..OpDef::EMPTY }, // 187 ADDTO
    OpDef { helper: "op_faddto", effect: Some((2, 0)), coercing: true, js: true, usage: "dict field_idx amount → | dict[field] += amount", ..OpDef::EMPTY }, // 188 FADDTO
    OpDef { helper: "op_finc", effect: Some((2, 0)), coercing: true, js: true, usage: "dict field_idx → | dict[field] += 1", ..OpDef::EMPTY }, // 189 FINC
    OpDef { helper: "op_json", effect: Some((1, 1)), js: true, usage: "str → v | parse JSON", ..OpDef::EMPTY }, // 190 JSON
    OpDef { helper: "op_unjson", effect: Some((1, 1)), js: true, usage: "v → str | serialize JSON", ..OpDef::EMPTY }, // 191 UNJSON
    OpDef { helper: "op_iter", effect: Some((1, 1)), js: true, usage: "h → it | create cursor", ..OpDef::EMPTY }, // 192 ITER
    OpDef { helper: "op_next", effect: Some((1, 1)), js: true, usage: "it → v more | more=0 exhausted", ..OpDef::EMPTY }, // 193 NEXT
    OpDef { helper: "op_collect", effect: Some((1, 1)), js: true, usage: "it → list | drain iterator", ..OpDef::EMPTY }, // 194 COLLECT
    OpDef { helper: "op_imap", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("iter_map"), callback_op: true, js: true, usage: "it fn → it' | lazy map", ..OpDef::EMPTY }, // 195 IMAP
    OpDef { helper: "op_ifilter", effect: Some((2, 1)), callback: Some((2, &[(0, 1)])), callback_name: Some("iter_filter"), callback_op: true, js: true, usage: "it pred_fn → it' | lazy filter", ..OpDef::EMPTY }, // 196 IFILTER
    OpDef { helper: "op_femit", effect: Some((2, 1)), caps: Some("fs.write"), js: true, usage: "path it → n | stream iterable to file", ..OpDef::EMPTY }, // 197 FEMIT
    OpDef { helper: "op_try", effect: Some((1, 1)), callback: Some((1, &[(0, 0)])), callback_name: Some("try"), js: true, usage: "body_fn → result ok | catch die", ..OpDef::EMPTY }, // 198 TRY
    OpDef { helper: "op_retry", js: true, usage: "n body_fn → result ok | try n+1 times", ..OpDef::EMPTY }, // 199 RETRY
    OpDef { helper: "op_spawn", effect: Some((1, 1)), callback: Some((1, &[(0, -1)])), callback_name: Some("spawn"), js: true, usage: "body_fn → chan | detached thread", ..OpDef::EMPTY }, // 200 SPAWN
    OpDef { helper: "op_vemin", effect: Some((2, 1)), coercing: true, js: true, usage: "arr arr → arr' | elementwise min", ..OpDef::EMPTY }, // 201 VEMIN
    OpDef { helper: "op_atoi", effect: Some((1, 1)), js: true, usage: "str → int | strtoll base 10", ..OpDef::EMPTY }, // 202 ATOI
    OpDef { helper: "op_atof", effect: Some((1, 1)), js: true, usage: "str → float | strtod", ..OpDef::EMPTY }, // 203 ATOF
    OpDef { helper: "op_itoa", effect: Some((1, 1)), js: true, usage: "int → str", ..OpDef::EMPTY }, // 204 ITOA
    OpDef { helper: "op_ftoa", effect: Some((1, 1)), js: true, usage: "float → str", ..OpDef::EMPTY }, // 205 FTOA
    OpDef { usage: "→ | marks program entry point", ..OpDef::EMPTY }, // 206 ENTRY
    OpDef { helper: "op_hasargs", effect: Some((0, 1)), caps: Some("host.argv"), js: true, usage: "→ 0/1 | true if argv has >1 element", ..OpDef::EMPTY }, // 207 HASARGS
    OpDef { helper: "op_argi", effect: Some((1, 1)), caps: Some("host.argv"), js: true, usage: "idx → int | argv[idx] parsed as int", ..OpDef::EMPTY }, // 208 ARGI
    OpDef { helper: "op_sortkeys", js: true, usage: "dict → key_list | keys + sort fused", ..OpDef::EMPTY }, // 209 SORTKEYS
    OpDef { helper: "op_topn", js: true, usage: "dict n → list | top-n [key value] pairs", ..OpDef::EMPTY }, // 210 TOPN
    OpDef { helper: "op_rangefold", effect: Some((3, 1)), callback: Some((3, &[(0, 2)])), callback_name: Some("range_reduce"), callback_op: true, js: true, usage: "n init fn → acc | fold over 0..n-1; fn is (acc i → acc)", ..OpDef::EMPTY }, // 211 RANGEFOLD
    OpDef { helper: "op_seq", effect: Some((2, 1)), js: true, usage: "a b → 0/1 | strict equality (===)", ..OpDef::EMPTY }, // 212 SEQ
    OpDef { helper: "op_sne", effect: Some((2, 1)), js: true, usage: "a b → 0/1 | strict inequality (!==)", ..OpDef::EMPTY }, // 213 SNE
    OpDef { helper: "op_transpose", effect: Some((1, 1)), coercing: true, js: true, usage: "mat → mat2 | transpose rows/cols (2-D tensor)", ..OpDef::EMPTY }, // 214 TRANSPOSE
    OpDef { usage: "v → v | mark value strict (no implicit coercion; compile-time)", ..OpDef::EMPTY }, // 215 STRICT
    OpDef { usage: "v → v | remove strictness from value (compile-time)", ..OpDef::EMPTY }, // 216 LOOSE
    OpDef { helper: "op_dcast", effect: Some((2, 1)), js: true, usage: "v type → v' | dynamic cast: explicit universal coercion (int/float/ptr/byte/str tag 9/struct id)", ..OpDef::EMPTY }, // 217 DCAST
    OpDef { helper: "op_dbg", effect: Some((0, 0)), js: true, usage: "v → v | peek: print 'dbg <site>: <value>' to stderr (smart rendering, value kept)", ..OpDef::EMPTY }, // 218 DBG
    OpDef { helper: "op_check", effect: Some((1, 0)), js: true, usage: "v → — | one-token assert: a falsy value dies 'check failed' at this line", ..OpDef::EMPTY }, // 219 CHECK
    OpDef { helper: "op_timer", effect: Some((0, 1)), js: true, usage: "— → ns | monotonic clock in nanoseconds (int; only differences are meaningful)", ..OpDef::EMPTY }, // 220 TIMER
    OpDef { helper: "op_memstats", effect: Some((0, 1)), js: true, usage: "— → dict | GC stats {gc: collects, objs: live objects, live: live bytes, alloc: total alloc bytes}", ..OpDef::EMPTY }, // 221 MEMSTATS
];

/// `(helper, slot)` for every slot with a helper, sorted by helper.
pub static HELPERS: [(&str, u16); 171] = [
    ("op_aadd", 72),
    ("op_add", 6),
    ("op_addto", 187),
    ("op_aget", 70),
    ("op_agg", 165),
    ("op_and", 9),
    ("op_apply", 41),
    ("op_argi", 208),
    ("op_argv", 163),
    ("op_arr", 23),
    ("op_aset", 71),
    ("op_atof", 203),
    ("op_atoi", 202),
    ("op_atom", 69),
    ("op_badd", 159),
    ("op_bfs", 182),
    ("op_bloom", 158),
    ("op_bnot", 113),
    ("op_btest", 160),
    ("op_buf", 38),
    ("op_bufcopy", 40),
    ("op_cap", 86),
    ("op_caps", 87),
    ("op_cas", 73),
    ("op_cast", 27),
    ("op_cat", 36),
    ("op_chan", 65),
    ("op_check", 219),
    ("op_chunk", 168),
    ("op_clone", 26),
    ("op_close", 68),
    ("op_collect", 194),
    ("op_dbg", 218),
    ("op_dcast", 217),
    ("op_dec", 12),
    ("op_del", 152),
    ("op_deq", 67),
    ("op_dfs", 183),
    ("op_dict", 56),
    ("op_div", 104),
    ("op_down", 101),
    ("op_drop", 83),
    ("op_ends", 103),
    ("op_enq", 66),
    ("op_eq", 106),
    ("op_every", 127),
    ("op_exec", 89),
    ("op_faddto", 188),
    ("op_fatof", 178),
    ("op_fatoi", 177),
    ("op_fbyte", 180),
    ("op_feach", 173),
    ("op_femit", 197),
    ("op_ffold", 174),
    ("op_fget", 176),
    ("op_filter", 125),
    ("op_finc", 189),
    ("op_find", 97),
    ("op_flat", 167),
    ("op_fmatch", 181),
    ("op_fmt", 37),
    ("op_free", 48),
    ("op_fsget", 179),
    ("op_fsplit", 175),
    ("op_ftoa", 205),
    ("op_gc", 50),
    ("op_get", 20),
    ("op_getq", 119),
    ("op_glob", 93),
    ("op_group", 164),
    ("op_gt", 108),
    ("op_gte", 22),
    ("op_has", 120),
    ("op_hasargs", 207),
    ("op_ifilter", 196),
    ("op_imap", 195),
    ("op_inc", 11),
    ("op_iter", 192),
    ("op_itoa", 204),
    ("op_join", 95),
    ("op_json", 190),
    ("op_keys", 122),
    ("op_len", 75),
    ("op_list", 62),
    ("op_loadx", 42),
    ("op_lpop", 64),
    ("op_lt", 107),
    ("op_lte", 15),
    ("op_malloc", 47),
    ("op_match", 90),
    ("op_memstats", 221),
    ("op_mmap", 172),
    ("op_mul", 8),
    ("op_next", 193),
    ("op_not", 109),
    ("op_now", 155),
    ("op_obj", 19),
    ("op_or", 110),
    ("op_orelse", 121),
    ("op_pow", 13),
    ("op_print", 54),
    ("op_push", 63),
    ("op_range", 123),
    ("op_rangefold", 211),
    ("op_rem", 105),
    ("op_repl", 98),
    ("op_replace", 91),
    ("op_retry", 199),
    ("op_rsplit", 92),
    ("op_scan", 55),
    ("op_seq", 212),
    ("op_set", 21),
    ("op_sh", 85),
    ("op_shl", 112),
    ("op_shp", 88),
    ("op_shr", 10),
    ("op_shutdown", 24),
    ("op_sizeof", 44),
    ("op_slice", 96),
    ("op_slurp", 161),
    ("op_sne", 213),
    ("op_some", 126),
    ("op_sort", 124),
    ("op_sortkeys", 209),
    ("op_spawn", 200),
    ("op_spit", 162),
    ("op_split", 94),
    ("op_sqrt", 14),
    ("op_starts", 102),
    ("op_storex", 43),
    ("op_sub", 7),
    ("op_tensor", 29),
    ("op_time", 156),
    ("op_timef", 157),
    ("op_timer", 220),
    ("op_topn", 210),
    ("op_transpose", 214),
    ("op_trim", 99),
    ("op_try", 198),
    ("op_typeof", 74),
    ("op_unique", 166),
    ("op_unjson", 191),
    ("op_up", 100),
    ("op_vand", 142),
    ("op_vargsort", 169),
    ("op_vcount", 145),
    ("op_vemax", 136),
    ("op_vemin", 201),
    ("op_veq", 137),
    ("op_vfold", 154),
    ("op_vgather", 146),
    ("op_vge", 140),
    ("op_vget", 185),
    ("op_vgt", 139),
    ("op_vle", 141),
    ("op_vlt", 138),
    ("op_vmap", 153),
    ("op_vmax", 150),
    ("op_vmean", 148),
    ("op_vmin", 149),
    ("op_vnot", 144),
    ("op_vor", 143),
    ("op_vsearchsorted", 170),
    ("op_vset", 186),
    ("op_vsum", 147),
    ("op_vwhere", 171),
    ("op_walk", 1),
    ("op_wchk", 59),
    ("op_weave_run", 58),
    ("op_wfind", 184),
    ("op_xor", 111),
];

/// Runtime helpers without a source-level slot (reached through lowering).
pub static INTERNAL: [OpDef; 1] = [
    OpDef { helper: "op_call", js: true, ..OpDef::EMPTY },
];

// The ops of the extensions loaded for the program being compiled
// (`ext::Extensions::install`). Rows are leaked to `'static` so they are
// served with the core table's own row type; the compiler is a batch
// process and the wasm build loads nothing from disk.
thread_local! {
    static EXT_OPS: std::cell::RefCell<Vec<&'static OpDef>> = std::cell::RefCell::new(Vec::new());
}

/// Publish (or replace) the extension ops of the program being compiled.
pub fn set_extensions(rows: Vec<&'static OpDef>) {
    EXT_OPS.with(|r| *r.borrow_mut() = rows);
}

/// Forget the extension ops (tests, and a compiler embedded in a process).
pub fn clear_extensions() {
    EXT_OPS.with(|r| r.borrow_mut().clear());
}

/// Is this helper an extension's op? Extension ops get their runtime
/// capability gate emitted at the call site; core ops gate themselves.
pub fn is_extension(helper: &str) -> bool {
    EXT_OPS.with(|r| r.borrow().iter().any(|d| d.helper == helper))
}

/// The row for a runtime helper name.
pub fn by_helper(h: &str) -> Option<&'static OpDef> {
    HELPERS
        .binary_search_by(|(k, _)| (*k).cmp(h))
        .ok()
        .map(|i| &OPS[HELPERS[i].1 as usize])
        .or_else(|| INTERNAL.iter().find(|d| d.helper == h))
        .or_else(|| EXT_OPS.with(|r| r.borrow().iter().copied().find(|d| d.helper == h)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::js_prelude::JS_PRELUDE;
    use crate::lex::{op_index, OP_NAMES};
    use crate::prelude::PRELUDE;

    fn all_helpers() -> Vec<&'static str> {
        HELPERS.iter().map(|(h, _)| *h).chain(INTERNAL.iter().map(|d| d.helper)).collect()
    }

    /// `name` as a whole word in `text`, immediately followed by one of
    /// `next` (a definition, a macro argument such as `UF_VEOP(op_vemax, …)`,
    /// or an export) — never as a longer identifier's tail.
    fn defined_as(text: &str, name: &str, next: &[char]) -> bool {
        text.match_indices(name).any(|(at, _)| {
            let before_ok = at == 0
                || (!text.as_bytes()[at - 1].is_ascii_alphanumeric() && text.as_bytes()[at - 1] != b'_');
            let after = text[at + name.len()..].chars().next();
            before_ok && after.map_or(false, |c| next.contains(&c))
        })
    }

    // The reverse index is sorted, duplicate-free, and agrees with the rows.
    #[test]
    fn helpers_index_is_consistent() {
        for w in HELPERS.windows(2) {
            assert!(w[0].0 < w[1].0, "HELPERS must stay sorted by helper: {:?} {:?}", w[0].0, w[1].0);
        }
        for (h, slot) in HELPERS {
            assert_eq!(OPS[slot as usize].helper, h);
        }
        assert_eq!(HELPERS.len(), OPS.iter().filter(|d| !d.helper.is_empty()).count());
        assert_eq!(OPS.len(), OP_NAMES.len(), "OPS is parallel to lex::OP_NAMES");
        for d in INTERNAL.iter() {
            assert!(!d.helper.is_empty() && by_helper(d.helper).map_or(false, |r| r.helper == d.helper));
        }
    }

    // Structured invariants the passes rely on.
    #[test]
    fn rows_respect_the_pass_contracts() {
        for d in OPS.iter().chain(INTERNAL.iter()) {
            // everything keyed by helper needs one
            if d.effect.is_some()
                || d.caps.is_some()
                || d.callback.is_some()
                || d.callback_name.is_some()
                || d.coercing
                || d.callback_op
                || d.js
            {
                assert!(!d.helper.is_empty(), "a helper-keyed fact on a helper-less row");
            }
            if let Some((total, slots)) = d.callback {
                assert!(total >= 1 && !slots.is_empty());
                for (idx, _) in slots {
                    assert!((*idx as i64) < total, "callback slot {idx} reads past the op's {total} operands");
                }
            }
            if let Some((pops, pushes)) = d.effect {
                assert!(pops >= 0 && pushes >= 0);
            }
        }
    }

    // Completeness against the runtimes: every helper is implemented in the
    // C prelude, and every JS-target op in the JS runtime. No test checked
    // this before — a missing implementation only surfaced at link time or
    // as a JS codegen rejection.
    #[test]
    fn every_helper_exists_in_the_c_runtime() {
        for h in all_helpers() {
            assert!(defined_as(PRELUDE, h, &['(', ',']), "{h} has no C implementation");
        }
    }

    #[test]
    fn every_js_op_exists_in_the_js_runtime() {
        for d in OPS.iter().chain(INTERNAL.iter()).filter(|d| d.js) {
            let h = d.helper;
            assert!(defined_as(JS_PRELUDE, h, &['(']), "{h} has no JS implementation");
            assert!(defined_as(JS_PRELUDE, h, &[':']), "{h} is not exported by RT");
        }
    }

    // `nk --skill` lists exactly the live ops.
    #[test]
    fn usage_is_available_for_every_live_op() {
        for (i, name) in OP_NAMES.iter().enumerate() {
            if !name.starts_with('~') {
                assert!(!OPS[i].usage.is_empty(), "{name} has no usage line");
                assert_eq!(op_index(name), Some(i));
            }
        }
    }

    // The fixed effects the abstract-stack walks (arity, strictness) model
    // must match the runtimes' actual pops/pushes. SPLIT had no effect while
    // both runtimes pop 2, and SLICE declared (2,1) while both pop 3
    // (seq a b) — each left the walks with a phantom cell or a poisoned
    // site. FMT legitimately stays dynamic: its pop count is 1 + the
    // format string's directive count (front/strict.rs recovers the shape
    // when the fmt operand is a literal).
    #[test]
    fn string_op_effects_match_the_runtimes() {
        let row = |name: &str| &OPS[op_index(name).expect("a live op")];
        assert_eq!(row("SPLIT").effect, Some((2, 1)));
        assert_eq!(row("SLICE").effect, Some((3, 1)));
        assert_eq!(row("FMT").effect, None);
    }
}
