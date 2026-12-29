use crate::ast::*;
use crate::lex::*;
use crate::sandbox::Caps;
use crate::user_err;
use std::collections::{HashMap, VecDeque};

// The whole-program passes (scope, merge, arity, strictness) live in
// `front/`; this module is the token → instruction lowering plus the
// small op tables the lowering itself needs.

// The string hash, shared with the C runtime (`uf_fnv`) and the JS runtime:
// FNV-1a's step over bytes with the project offset basis 1469598103934665603
// (not the standard 14695981039346656037). It decides dict slot order and the
// method-table hashes — do not "correct" it (comp/runtime/c/selftest.c pins it).
pub fn fnv64(s: &str) -> i64 {
    let mut h: u64 = 1469598103934665603;
    for b in s.as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    h as i64
}

// v16 methods campaign: built-in ops whose primary operand is a value of a
// built-in type are METHODS — the bare token is sugar for `selector+send`,
// dispatching through the method table (user @Type entries with the same
// (type key, selector) override the built-in). (opcode name, selector,
// operand count incl. the receiver). The receiver is always the FIRST
// pushed operand; the send window holds it LAST, so the built-in fallback
// rotates the window right by one before calling the helper.
pub const MIGRATED: &[(&str, &str, usize)] = &[
    // tranche 1: the container protocol (universal methods)
    ("GET", "get", 2), ("SET", "set", 3), ("GETQ", "get_or_zero", 2),
    ("HAS", "contains", 2), ("KEYS", "keys", 1), ("DEL", "remove", 2),
    ("LEN", "length", 1), ("TYPEOF", "type_of", 1),
    // tranche 2: strings
    ("SPLIT", "split", 2), ("JOIN", "join", 2), ("SLICE", "slice", 3),
    ("FIND", "find", 2), ("REPL", "replace_all", 3), ("TRIM", "trim", 1),
    ("UP", "uppercase", 1), ("DOWN", "lowercase", 1),
    ("STARTS", "starts_with", 2), ("ENDS", "ends_with", 2),
    ("MATCH", "regex_match", 2), ("REPLACE", "regex_replace", 3),
    ("RSPLIT", "regex_split", 2), ("GLOB", "glob_match", 2),
    ("ATOI", "parse_int", 1), ("ATOF", "parse_float", 1),
    // tranche 3: sequences, vectors, dicts
    ("PUSH", "append", 2), ("POP", "pop", 1), ("SORT", "sort", 1),
    ("FILTER", "filter", 2), ("SOME", "any", 2), ("EVERY", "all", 2),
    ("UNIQUE", "unique", 1), ("FLAT", "flatten", 1), ("CHUNK", "chunk", 2),
    ("GROUP", "group_by", 2), ("AGG", "aggregate", 2),
    ("VMAP", "array_map", 2), ("VFOLD", "array_reduce", 3),
    ("VEMAX", "array_max", 2), ("VEMIN", "array_min", 2),
    ("VARGSORT", "array_argsort", 1), ("VSEARCHSORTED", "array_search_sorted", 2),
    ("VGATHER", "array_gather", 2), ("VWHERE", "array_where", 3),
    ("VGET", "array_get", 2), ("VSET", "array_set", 3),
    ("VEQ", "scalar_eq", 2), ("VLT", "scalar_lt", 2), ("VGT", "scalar_gt", 2),
    ("VGE", "scalar_gte", 2), ("VLE", "scalar_lte", 2),
    ("VAND", "bitmap_and", 2), ("VOR", "bitmap_or", 2),
    ("VNOT", "bitmap_not", 1), ("VCOUNT", "bitmap_count", 1),
    ("ADDTO", "add_to", 3), ("TOPN", "top_n", 2), ("SORTKEYS", "sort_keys", 1),
    ("CLONE", "copy", 1),
    ("VSUM", "sum", 1), ("VMEAN", "mean", 1), ("VMIN", "min", 1), ("VMAX", "max", 1),
    ("UNJSON", "to_json", 1), ("JSON", "parse_json", 1),
    // tranche 4: structured handles
    ("ENQ", "enqueue", 2), ("DEQ", "dequeue", 1), ("CLOSE", "close", 1),
    ("AGET", "atomic_get", 1), ("ASET", "atomic_set", 2),
    ("AADD", "atomic_add", 2), ("CAS", "cas", 3),
    ("BADD", "bloom_add", 2), ("BTEST", "bloom_test", 2),
    ("NEXT", "next", 1), ("COLLECT", "collect", 1),
    ("IMAP", "iter_map", 2), ("IFILTER", "iter_filter", 2),
    ("TRANSPOSE", "transpose", 1),
];

/// v16.1 helper methods: dispatch-only selectors with no bare op — the
/// implementations live in both preludes (prelude.rs / js_prelude.rs) and
/// the send fallbacks call them directly. (selector, arity incl. receiver,
/// prelude helper name.)
pub const HELPER_METHODS: &[(&str, usize, &str)] = &[
    ("partition", 2, "op_partition"),  // Wove batch(): n balanced groups
    ("pairs", 1, "op_pairs"),           // Wove undict(): dict -> [[k v] ...]
    ("dict", 1, "op_pairs_dict"),       // Wove redict(): [[k v] ...] -> dict
    ("compact", 1, "op_compact"),       // Wove denone(): drop nulls only
    ("merge", 2, "op_merge"),           // dict merge, in place, right wins
];

pub fn is_migrated_op(name: &str) -> bool {
    MIGRATED.iter().any(|(n, _, _)| *n == name)
}

pub fn migrated_selector(name: &str) -> &'static str {
    // callers are guarded by is_migrated_op; the empty fallback is unreachable
    MIGRATED.iter().find(|(n, _, _)| *n == name).map(|(_, s, _)| *s).unwrap_or("")
}

pub fn migrated_of_hash(h: i64) -> Option<(&'static str, &'static str, usize)> {
    MIGRATED.iter().find(|(_, s, _)| fnv64(s) == h).copied()
}

/// Rewrite bare-token pairs [PushI(hash), Send] in place: the pair becomes
/// [Simple(helper), Nop] when no user method shares the selector — same
/// length (no pc shifts), and the bare form costs exactly what it did
/// before the campaign. Called after merge (all user methods are known).
pub fn specialize_builtin_sends(p: &mut Program) {
    let user_hashes: std::collections::HashSet<i64> = p.methods.iter().map(|(_, mh, _)| *mh).collect();
    let mut i = 0;
    while i + 1 < p.ins.len() {
        if let (Ins::PushI(h), Ins::Send) = (&p.ins[i].op, &p.ins[i + 1].op) {
            if !user_hashes.contains(h) {
                if let Some((opname, _, n)) = migrated_of_hash(*h) {
                    // Arity 1 only: the receiver (pushed by the quote, on
                    // top) is already the op's single operand. With args
                    // below (arity >= 2) the op wants receiver-FIRST order —
                    // keep the Send and let the runtime builtin dispatch
                    // rotate (uf_rot1 / the JS splice) into place.
                    if n == 1 {
                        p.ins[i].op = simple_ins(opname);
                        p.ins[i + 1].op = Ins::Nop;
                    }
                }
            }
        }
        i += 1;
    }
}

// method dispatch type key: struct names -> 1000+sid; otherwise the value's
// tag (identical to what `type_of` reports — HT_* for handles, T_* for
// scalars), so `@list` methods dispatch on any list, `@Point` on its objs
pub fn method_typekey(name: &str, structs: &StructMap) -> Option<i64> {
    if let Some((_, _, sid)) = structs.get(name) {
        return Some(1000 + sid);
    }
    match name {
        "int" => Some(0),
        "float" => Some(1),
        "ptr" | "handle" => Some(2),
        "byte" => Some(3),
        "bool" => Some(21),
        "arr" | "array" => Some(5),
        "tensor" => Some(6),
        "dyn" | "list" => Some(7),
        "map" | "dict" => Some(8),
        "str" => Some(9),
        "ring" | "chan" => Some(10),
        "atom" => Some(11),
        "buf" | "buffer" => Some(12),
        "obj" => Some(13),
        "bitmap" => Some(14),
        "time" => Some(15),
        "dur" => Some(16),
        "bloom" => Some(17),
        "iter" => Some(18),
        "set" => Some(19),
        "matrix" => Some(20),
        _ => None,
    }
}

// sandbox: compile-time capability gate for opcodes. Reports the op,
// capability, active policy, and remedy when a gated op is denied.
fn gate_op(name: &str, caps: &Caps, line: u32) {
    let (cap, need, mnem): (&str, &str, &str) = match name {
        "SH" => ("proc", "proc", "shell"),
        "SHP" => ("proc", "proc", "shell_stream"),
        "EXEC" => ("proc", "proc", "execute"),
        "SLURP" => ("fs.read", "fs.read", "read_file"),
        "WALK" => ("fs.read", "fs.read", "walk"),
        "SPIT" => ("fs.write", "fs.write", "write_file"),
        "MMAP" => ("fs.mmap", "fs.read + fs.write", "mmap"),
        "FEACH" => ("fs.read", "fs.read", "file_each_line"),
        "FFOLD" => ("fs.read", "fs.read", "file_fold_lines"),
        "FSPLIT" => ("fs.read", "fs.read", "file_split_lines"),
        "FMATCH" => ("fs.read", "fs.read", "file_match_lines"),
        "FEMIT" => ("fs.write", "fs.write", "file_emit"),
        "MALLOC" => ("raw.mem", "raw.mem", "malloc"),
        "FREE" => ("raw.mem", "raw.mem", "free"),
        "BUF" => ("raw.mem", "raw.mem", "buffer"),
        "BUFCOPY" => ("raw.mem", "raw.mem", "copy_memory"),
        "LOADX" => ("raw.mem", "raw.mem", "load"),
        "STOREX" => ("raw.mem", "raw.mem", "store"),
        "ARGV" => ("host.argv", "host.argv", "argv"),
        "HASARGS" => ("host.argv", "host.argv", "has_args"),
        "ARGI" => ("host.argv", "host.argv", "arg_index"),
        _ => return,
    };
    gate_cap(mnem, cap, need, caps, line);
}

/// The sandbox diagnostic for a gated op whose capability is denied.
fn gate_cap(mnem: &str, cap: &str, need: &str, caps: &Caps, line: u32) {
    if !caps.cap(cap) {
        user_err!(
            "sandbox",
            Some(line),
            "sandbox: `{}` is disabled — capability `{}` is denied by policy '{}' ({}); grant it for this run with `--allow {}`, allow it in a sandbox config, or run under a broader policy (e.g. `nks --policy build`)",
            mnem, need, caps.policy_name, caps.origin, need
        );
    }
}

fn pi(p: &mut Program, op: Ins, line: u32) {
    // a single-TU parse: file 0 (merge_tus stamps each TU's index)
    p.ins.push(op.at(line, 0));
}

// v13: `ret` is a prefix keyword whose operand is the following expression
// tokens (e.g. `ret 0`, `ret a@ b@ add`, `ret out@ err@ code@`). The parser
// rewrites `ret X...` into `X... ret` by pulling the operand tokens off the
// queue and re-pushing them ahead of the RET. The operand runs until the
// next statement boundary (label, directive, task, another ret, or a
// literal closer). In valid v13 code the ret is the last statement of its
// body, so the operand is exactly the return expression.
fn is_hard_boundary(t: &(u32, Tok)) -> bool {
    matches!(&t.1,
        Tok::LabelDef(_) | Tok::AnonDef | Tok::AnonCall | Tok::Task { .. } | Tok::TaskEnd(_) | Tok::Wrun(_)
        | Tok::Entry | Tok::MacroDef(..) | Tok::StructDef(..) | Tok::Import(_)
        | Tok::Export(_) | Tok::Use(_) | Tok::Mod(_) | Tok::Pub
        | Tok::Extern(_) | Tok::Method(_)
        // control flow ends the ret's operand expression: `ret` is the
        // last statement, and `expr if_else ret` (v12 style) covers
        // branch-returning rets via the real-stack fallback
        | Tok::Op("RET" | "IF" | "IFELSE" | "WHILE" | "FOR")
    ) || matches!(&t.1, Tok::Ident(n) if matches!(n.as_str(), "@flush" | "@liststart" | "@dictstart" | "@listlit" | "@dictlit"))
    // only the five internal rewrite sentinels end an operand; the
    // source-level @sizeof:/@offset:/@objsize:/@cast: sentinels are
    // ordinary operand tokens (ret _size_of Pt must keep its ret last)
}

fn retired_op_panic(name: &str, line: u32) -> ! {
    let retired_name = match name {
        "~2" => "ovr",
        "~3" => "drop",
        "~4" => "swp",
        "~5" => "pick",
        _ => name,
    };
    user_err!("parse", Some(line), "'{}' is retired in v12 — use named variables instead", retired_name)
}

/// Label placement is order-independent: a top-level label body that has
/// main-flow code after it is hoisted behind all main code, so `pc 0` is
/// always the main flow and a label's `ret` can never absorb following main
/// code as its return operand. Without this, `helper: … ret` before or
/// between main statements makes pc 0 enter the helper (arity death) and its
/// greedy `ret` swallows the main statements that follow.
///
/// The scan walks the raw token stream before parsing and partitions it into
/// main code and label bodies:
/// - a body runs from its `LabelDef` (plus any pending `pub`/`export`/`@Type`
///   markers) to its first `ret` at anon-depth 0, plus that `ret`'s
///   operand tokens **on the same line** (the canonical `ret expr` spelling;
///   multi-line absorption would defeat the fix) — or to a depth-0
///   `if_else` / `break` / `continue`, which end a body without a `ret`;
/// - declarations (struct/use/import/extern/mod/macro) and weave/task/entry
///   tokens stay with main in order;
/// - the stream is rebuilt only when a body is followed by more main code
///   (canonical main-first programs come out byte-identical); otherwise the
///   queue is left untouched.
/// Any shape the scan does not model (unterminated body, nested label, task
/// tokens inside a body) bails out with the queue untouched.
fn hoist_leading_labels(q: &mut VecDeque<(u32, Tok)>) {
    let n = q.len();
    let mut main: Vec<(u32, Tok)> = Vec::new();
    let mut bodies: Vec<Vec<(u32, Tok)>> = Vec::new();
    let mut reorder = false;
    let mut i = 0;
    while i < n {
        if !matches!(q[i].1, Tok::LabelDef(_)) {
            // An anonymous function in the main flow is one unit of main
            // code: step over its whole body the way parse_anon delimits it
            // (to the bare `ret` that closes it; nested ones nest). Bailing
            // out here instead left a labels-first queue untouched, so
            // execution began inside the first label and its `ret` absorbed
            // the main flow's first tokens: the program silently did nothing.
            if matches!(q[i].1, Tok::AnonDef | Tok::AnonCall) {
                let mut depth = 1i32;
                let mut j = i + 1;
                loop {
                    if j >= n {
                        return; // unterminated: the parser reports it
                    }
                    match &q[j].1 {
                        Tok::AnonDef | Tok::AnonCall => depth += 1,
                        Tok::Op("RET") => {
                            depth -= 1;
                            if depth == 0 {
                                break;
                            }
                        }
                        // a label inside an anonymous body: the parser reports it
                        Tok::LabelDef(_) | Tok::Entry => return,
                        _ => {}
                    }
                    j += 1;
                }
                if !bodies.is_empty() {
                    reorder = true;
                }
                main.extend(q.iter().skip(i).take(j - i + 1).cloned());
                i = j + 1;
                continue;
            }
            let t = q[i].clone();
            // pending markers (pub/export/@Type) attach to a coming label —
            // they are not main flow and never trigger a reorder by themselves
            let is_marker = matches!(t.1, Tok::Pub | Tok::Export(_) | Tok::Method(_));
            if !is_marker && !bodies.is_empty() {
                reorder = true;
            }
            main.push(t);
            i += 1;
            continue;
        }
        let mut j = i + 1;
        let mut depth = 0i32;
        let end;
        loop {
            if j >= n {
                return; // unterminated body: leave the stream untouched
            }
            match &q[j].1 {
                Tok::AnonDef | Tok::AnonCall => {
                    depth += 1;
                    j += 1;
                }
                Tok::Op("RET") => {
                    if depth == 0 {
                        // the ret's operand expression: same line only
                        let mut k = j + 1;
                        let mut first = true;
                        while k < n && q[k].0 == q[j].0 {
                            if is_hard_boundary(&q[k])
                                || (!first && matches!(&q[k].1, Tok::List(_) | Tok::Dict(_)))
                            {
                                break;
                            }
                            first = false;
                            k += 1;
                        }
                        end = k - 1;
                        break;
                    }
                    depth -= 1;
                    j += 1;
                }
                // A body may also end in a transfer rather than a `ret` (SPEC
                // "Return values and stack draining"): `if_else` continues in
                // one of its branches, `break`/`continue` are loop exits.
                // Without this the scan ran past such a body into the next
                // label and bailed — a labels-first program then kept the
                // old layout and started inside its first label.
                //
                // Such a token ends the body only when another label (or its
                // pending markers) follows: mid-body it is an operand
                // (`… break if`) or statements resume after it. When main
                // code follows directly the two are indistinguishable, so
                // the scan keeps looking for a `ret` as before.
                Tok::Op("IFELSE") | Tok::Op("BREAK") | Tok::Op("CONT")
                    if depth == 0
                        && matches!(&q[j + 1].1, Tok::LabelDef(_) | Tok::Pub | Tok::Export(_) | Tok::Method(_)) =>
                {
                    end = j;
                    break;
                }
                // shapes the scan does not model: bail out entirely
                Tok::LabelDef(_)
                | Tok::Entry
                | Tok::Task { .. }
                | Tok::TaskEnd(_)
                | Tok::Wrun(_)
                | Tok::WSave => return,
                _ => j += 1,
            }
        }
        // pending pub/export/@Type markers attach to this label: lift them
        // out of the main tail into the body (they were the last i-start
        // tokens appended to main)
        let mut start = i;
        while start > 0 && matches!(&q[start - 1].1, Tok::Pub | Tok::Export(_) | Tok::Method(_)) {
            start -= 1;
        }
        let nmark = i - start;
        let mut body: Vec<(u32, Tok)> = if nmark > 0 {
            main.split_off(main.len() - nmark)
        } else {
            Vec::new()
        };
        body.extend(q.range(i..=end).cloned());
        bodies.push(body);
        i = end + 1;
    }
    if reorder {
        if std::env::var("NK_DBG_HOIST").is_ok() {
            eprintln!(
                "[hoist] {} bodies moved behind main ({} main tokens)",
                bodies.len(),
                main.len()
            );
        }
        let mut out = main;
        for b in bodies {
            out.extend(b);
        }
        *q = out.into_iter().collect();
    }
}

/// Single-TU parse state threaded through the token loop: the unit under
/// construction, the token queue, and the macro/label/weave bookkeeping.
struct ParseCtx<'a> {
    p: Program,
    q: VecDeque<(u32, Tok)>,
    macros: HashMap<String, Vec<(u32, Tok)>>,
    structs: &'a mut StructMap,
    caps: &'a Caps,
    dtemp_ctr: usize,
    pending_export: Option<String>,
    pending_pub: bool,
    pending_method: Option<String>,
    weave_ctr: usize,
    cur_weave: Vec<(String, Vec<Param>, i64)>,
    expand_depth: usize,
    // v16 anonymous labels: collected bodies wait here and are appended to
    // the token stream after the main flow drains, so the PushAddr emitted
    // at the collection site stays adjacent to its consumer
    anon_ctr: usize,
    hoisted_anon: Vec<(String, Vec<(u32, Tok)>)>,
    weave_methods_done: bool,
    saved_weave: bool,
    // the extensions this file `use`s: every loaded one, and this file's
    // own in `use` order (None = core words only)
    ext: Option<(&'a crate::ext::Extensions, &'a [usize])>,
}

impl<'a> ParseCtx<'a> {
    /// The extension op a source word denotes in this file.
    fn ext_op(&self, word: &str) -> Option<&'a crate::ext::ExtOp> {
        let (all, tu) = self.ext?;
        all.lookup(tu, word)
    }

    /// A variable, parameter or destructuring bind may not take an
    /// extension op's word: one name, one meaning.
    fn reject_ext_name(&self, n: &str, line: u32) {
        if let Some(op) = self.ext_op(n) {
            user_err!("parse", Some(line), "'{}' is an op of extension \"{}\" — rename the variable (one name, one meaning)", n, op.ext);
        }
    }

    fn run(&mut self) {
        hoist_leading_labels(&mut self.q);
        loop {
            while let Some((line, t)) = self.q.pop_front() {
                match t {
                Tok::Op("RET") => self.parse_ret(line),
                Tok::Op("FOR") => pi(&mut self.p, Ins::For, line),
                Tok::Op("IF") => pi(&mut self.p, Ins::If, line),
                Tok::Op("IFELSE") => pi(&mut self.p, Ins::IfElse, line),
                Tok::Op("WHILE") => pi(&mut self.p, Ins::While, line),
                Tok::Op("BREAK") => pi(&mut self.p, Ins::Break, line),
                Tok::Op("CONT") => pi(&mut self.p, Ins::Cont, line),
                Tok::Op("STRICT") => pi(&mut self.p, Ins::Strict, line),
                Tok::Op("LOOSE") => pi(&mut self.p, Ins::Loose, line),
                Tok::Op("CAST") => self.parse_cast(line),
                // v16 methods campaign: bare migrated tokens stay direct op
                // calls (the built-in, a.k.a. the "super" form); only the
                // dotted 'recv.method send dispatches through the method
                // table, where user @Type overrides take precedence
                Tok::Op(name) if name.starts_with('~') => retired_op_panic(name, line),
                Tok::Op(name) => {
                    gate_op(name, self.caps, line);
                    pi(&mut self.p, simple_ins(name), line)
                }
                Tok::PushI(v) => pi(&mut self.p, Ins::PushI(v), line),
                Tok::PushBool(v) => {
                    pi(&mut self.p, Ins::PushI(v as i64), line);
                    pi(&mut self.p, Ins::PushI(21), line);
                    pi(&mut self.p, simple_ins("CAST"), line);
                }
                Tok::PushF(v) => pi(&mut self.p, Ins::PushF(v), line),
                Tok::PushS(s) => {
                    let idx = self.p.strings.len();
                    self.p.strings.push(s);
                    pi(&mut self.p, Ins::PushS(idx), line);
                }
                Tok::Jump(op, label) => self.parse_jump(op, label, line),
                Tok::SetV(n) => self.parse_set_global(n, line),
                Tok::GetV(n) => {
                    if !self.p.vars.contains(&n) {
                        self.p.vars.push(n.clone());
                    }
                    pi(&mut self.p, Ins::GetV(n), line);
                }
                Tok::LocalSet(n) => self.parse_set_local(n, line),
                Tok::LocalGet(n) => {
                    pi(&mut self.p, Ins::LocalGet(n), line);
                }
                Tok::Discard => self.parse_discard(line),
                Tok::Destr(n, k) => self.parse_destructure(Some((n, k)), line),
                Tok::DestrDiscard => self.parse_destructure(None, line),
                Tok::IncLocal(n) => self.parse_rmw(n, false, true, line),
                Tok::AddLocal(n) => self.parse_rmw(n, false, false, line),
                Tok::IncGlobal(n) => self.parse_rmw(n, true, true, line),
                Tok::AddGlobal(n) => self.parse_rmw(n, true, false, line),
                Tok::Import(im) => self.parse_import(im, line),
                Tok::ManifestImport(im) => self.parse_manifest_import(im),
                Tok::Export(n) => self.pending_export = Some(n),
                Tok::Use(spec) => self.parse_use(spec, line),
                Tok::Mod(n) => self.p.modname = Some(n),
                Tok::Pub => self.pending_pub = true,
                Tok::Extern(n) => self.parse_extern(n, line),
                Tok::MacroDef(n, body) => {
                    self.macros.insert(n, body);
                }
                Tok::StructDef(n, fields) => self.parse_struct(n, fields, line),
                Tok::Method(tname) => self.pending_method = Some(tname),
                Tok::Sys(n) => self.parse_syscall(n, line),
                Tok::Task { name, count, body } => self.parse_task(name, count, body, line),
                Tok::TaskEnd(skip) => {
                    // v13: the task body ends with the user's explicit `ret`;
                    // the skip label just marks where the next unit begins
                    self.p.labels.insert(skip, self.p.ins.len());
                    self.p.set_label_line(self.p.ins.len(), line);
                }
                Tok::List(body) => self.requeue_literal(body, "@liststart", "@listlit", line),
                Tok::Dict(body) => self.requeue_literal(body, "@dictstart", "@dictlit", line),
                Tok::Wrun(terminal) => self.parse_wrun(terminal, line),
                Tok::WSave => {
                    // v16: `save w!` — consume an immediately following store
                    // and bind the Weave value to a SHARED var (the task
                    // labels are already emitted by now, so a plain store
                    // would be frame-local and cross-body reads would fail)
                    let bind = match self.q.front() {
                        Some((_, Tok::LocalSet(n))) => Some(n.clone()),
                        _ => None,
                    };
                    self.parse_wsave(line);
                    if let Some(n) = bind {
                        self.q.pop_front();
                        if !self.p.vars.contains(&n) {
                            self.p.vars.push(n.clone());
                        }
                        pi(&mut self.p, Ins::LocalSet(n.clone()), line);
                        if !self.p.forced_shared.contains(&n) {
                            self.p.forced_shared.push(n);
                        }
                    }
                }
                Tok::LabelDef(n) => self.parse_label_def(n, line),
                Tok::AnonDef => self.parse_anon(false, line),
                Tok::AnonCall => self.parse_anon(true, line),
                Tok::Entry => {
                    self.p.labels.insert("entry".to_string(), self.p.ins.len());
                    self.p.set_label_line(self.p.ins.len(), line);
                    self.p.entry_label = Some("entry".to_string());
                }
                Tok::Ident(n) => self.parse_ident(n, line),
            }
            }
            // v16: hoisted anonymous bodies append to the stream once the
            // main flow drains; processing a body may hoist more (nested
            // anon defs), so drain until both queues are empty
            if self.q.is_empty() && !self.hoisted_anon.is_empty() {
                // the main flow must never fall into a hoisted body
                if !matches!(
                    self.p.ins.last().map(|r| &r.op),
                    Some(Ins::Ret) | Some(Ins::Break) | Some(Ins::Cont) | Some(Ins::Goto(_)) | Some(Ins::IfElse)
                ) {
                    if std::env::var("NK_DBG_ANON").is_ok() { eprintln!("[flush] synthetic Ret at ins {}", self.p.ins.len()); }
                    pi(&mut self.p, Ins::Ret, 0);
                } else if std::env::var("NK_DBG_ANON").is_ok() { eprintln!("[flush] last ins already a terminator, len={}", self.p.ins.len()); }
                let rest = std::mem::take(&mut self.hoisted_anon);
                for (name, body) in rest {
                    let start_line = body.first().map(|&(l, _)| l).unwrap_or(0);
                    self.q.push_back((start_line, Tok::LabelDef(name)));
                    for t in body {
                        self.q.push_back(t);
                    }
                }
            }
            // v16: synthesize the built-in @Weave methods once (a user
            // declaration of the same (Weave, name) wins and is kept)
            if self.q.is_empty() && self.hoisted_anon.is_empty() && !self.weave_methods_done && self.saved_weave {
                self.weave_methods_done = true;
                // the main flow must never fall into a synthesized body
                if !matches!(
                    self.p.ins.last().map(|r| &r.op),
                    Some(Ins::Ret) | Some(Ins::Break) | Some(Ins::Cont) | Some(Ins::Goto(_)) | Some(Ins::IfElse)
                ) {
                    pi(&mut self.p, Ins::Ret, 0);
                }
                if let Some(&(_, _, sid)) = self.structs.get("Weave") {
                    let tk = 1000 + sid as i64;
                    let have = |nm: &str| self.p.methods.iter().any(|(t, m, _)| *t == tk && *m == fnv64(nm));
                    let mut toks: Vec<(u32, Tok)> = Vec::new();
                    macro_rules! m { ($tok:expr) => { toks.push((0, $tok)); } }
                    if !have("add") {
                        // add takes one spec dict {name fn in count} + the
                        // receiver; fields bind to locals first (del-shape)
                        m!(Tok::Method("Weave".into()));
                        m!(Tok::LabelDef("add".into()));
                        for n in ["__w", "__spec"] { m!(Tok::LocalSet(n.into())); }
                        // sf = spec "fn" get; si = spec "in" get; sc = spec "count" get
                        m!(Tok::LocalGet("__spec".into()));
                        m!(Tok::PushS("fn".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::LocalSet("__sf".into()));
                        m!(Tok::LocalGet("__spec".into()));
                        m!(Tok::PushS("in".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::LocalSet("__si".into()));
                        m!(Tok::LocalGet("__spec".into()));
                        m!(Tok::PushS("count".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::LocalSet("__sc".into()));
                        // d = w "tasks" get
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::PushS("tasks".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::LocalSet("__d".into()));
                        // d spec.name [sf si sc] set
                        m!(Tok::LocalGet("__d".into()));
                        m!(Tok::LocalGet("__spec".into()));
                        m!(Tok::PushS("name".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::List(vec![
                            (0, Tok::LocalGet("__sf".into())),
                            (0, Tok::LocalGet("__si".into())),
                            (0, Tok::LocalGet("__sc".into())),
                        ]));
                        m!(Tok::Op("SET"));
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::Op("RET"));
                    }
                    if !have("del") {
                        m!(Tok::Method("Weave".into()));
                        m!(Tok::LabelDef("del".into()));
                        for n in ["__w", "__n"] { m!(Tok::LocalSet(n.into())); }
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::PushS("tasks".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::LocalGet("__n".into()));
                        m!(Tok::Op("DEL"));
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::Op("RET"));
                    }
                    if !have("run") {
                        m!(Tok::Method("Weave".into()));
                        m!(Tok::LabelDef("run".into()));
                        m!(Tok::LocalSet("__w".into()));
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::PushS("tasks".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::Op("WRUN_DYN"));
                        m!(Tok::Op("RET"));
                    }
                    if !have("check") {
                        m!(Tok::Method("Weave".into()));
                        m!(Tok::LabelDef("check".into()));
                        m!(Tok::LocalSet("__w".into()));
                        m!(Tok::LocalGet("__w".into()));
                        m!(Tok::PushS("tasks".into()));
                        m!(Tok::Op("GET"));
                        m!(Tok::Op("WCHK"));
                        m!(Tok::Op("RET"));
                    }
                    for t in toks {
                        self.q.push_back(t);
                    }
                }
            }
            if self.q.is_empty() {
                break;
            }
        }
    }
    fn parse_ret(&mut self, line: u32) {
        let mut operand: Vec<(u32, Tok)> = Vec::new();
        let mut first = true;
        while let Some(t2) = self.q.front() {
            if is_hard_boundary(t2) || (!first && matches!(&t2.1, Tok::List(_) | Tok::Dict(_))) {
                break;
            }
            first = false;
            operand.push(self.q.pop_front().unwrap());
        }
        if operand.is_empty() {
            // bare ret — return null
            pi(&mut self.p, Ins::Ret, line);
        } else {
            // rewrite `ret X...` into `flush X... ret`: flush the
            // values pushed before the operand to the real stack, so
            // the ret's count rule sees only the values the operand
            // itself leaves (strays get drained at the return)
            self.q.push_front((line, Tok::Op("RET")));
            for t2 in operand.into_iter().rev() {
                self.q.push_front(t2);
            }
            self.q.push_front((line, Tok::Ident("@flush".to_string())));
        }
    }

    fn parse_cast(&mut self, line: u32) {
        // v14.1: _cast between all static-castable types. The
        // immediate stays prefix preprocessing: a literal operand
        // [v, type-id, CAST] folds at parse time (int<->float);
        // every other shape lowers to the runtime static-cast
        // helper (scalar conversions + checked struct downcast).
        let ty_lit = match self.p.ins.last().map(|r| &r.op) {
            Some(Ins::PushI(t)) => Some(*t),
            _ => None,
        };
        let val_lit = match self.p.ins.get(self.p.ins.len().wrapping_sub(2)).map(|r| &r.op) {
            Some(Ins::PushI(v)) => Some((*v as f64, true)),
            Some(Ins::PushF(v)) => Some((*v, false)),
            _ => None,
        };
        match (ty_lit, val_lit) {
            (Some(0), Some((v, true))) => {
                self.p.ins.pop();
                self.p.ins.pop();
                pi(&mut self.p, Ins::PushI(v as i64), line);
            }
            (Some(0), Some((v, false))) => {
                self.p.ins.pop();
                self.p.ins.pop();
                pi(&mut self.p, Ins::PushI(v as i64), line);
            }
            (Some(1), Some((v, true))) => {
                self.p.ins.pop();
                self.p.ins.pop();
                pi(&mut self.p, Ins::PushF(v), line);
            }
            (Some(1), Some((_, false))) => {
                // float -> float: the cast is the identity
                self.p.ins.pop();
            }
            _ => pi(&mut self.p, simple_ins("CAST"), line),
        }
    }

    fn parse_jump(&mut self, op: &'static str, label: String, line: u32) {
        match op {
            "ADDR" => {
                // method reference: 'recv.method loads the receiver and
                // pushes the selector — the one send form. The bare
                // 'method selector was removed with the built-in methods
                // campaign (a bare stack-top selector has no receiver).
                if let Some((recv, meth)) = label.split_once('.') {
                    // v16: the dotted quote IS the call — recv + selector +
                    // dispatch, self-applying (send retired)
                    self.parse_ident(recv.to_string(), line);
                    pi(&mut self.p, Ins::PushI(fnv64(meth)), line);
                    pi(&mut self.p, Ins::Send, line);
                } else {
                    // v16: a bare label reference is an implicit fn load (the
                    // merge rewrites it); 'name is the call form
                    user_err!(
                        "parse",
                        Some(line),
                        "the quoted-address form was removed — write `{}` bare (a label reference is an implicit fn load) or `'{}` to call it",
                        label, label
                    );
                }
            }
            "CALL" => {
                if let Some(ii) = self.p.imports.iter().position(|im| im.name == label) {
                    pi(&mut self.p, Ins::CallExt(ii), line);
                } else {
                    pi(&mut self.p, Ins::Call(label), line);
                }
            }
            "JMP" => user_err!("parse", Some(line), "jmp removed — use entry/if/while/for"),
            "JZ" => user_err!("parse", Some(line), "jz removed — use if/ifelse/while"),
            "JE" => user_err!("parse", Some(line), "je removed — use if/ifelse"),
            _ => unreachable!(),
        }
    }
    fn parse_set_global(&mut self, n: String, line: u32) {
        if !self.p.vars.contains(&n) {
            self.p.vars.push(n.clone());
        }
        pi(&mut self.p, Ins::SetV(n), line);
    }

    fn parse_set_local(&mut self, n: String, line: u32) {
        if self.macros.contains_key(&n) {
            user_err!("parse", Some(line), "name '{}' collides with a macro — macros take precedence over implicit loads; rename one", n);
        }
        self.reject_ext_name(&n, line);
        pi(&mut self.p, Ins::LocalSet(n), line);
    }

    fn parse_discard(&mut self, line: u32) {
        user_err!("parse", Some(line), "_! is only valid as a label or task parameter bind (a destructuring discard is _#)");
    }

    // v15.1: explicit destructure bind run (`x# y#key _#`). The run peeks
    // the structure on the stack into a hidden temp — the store is
    // pass-through, so the structure stays on the stack — then each bind
    // fetches (positional slot i, or a dict key / obj field via GET — a loud
    // die on non-container, out-of-bounds slot, or missing key/field), binds
    // it with a pass-through store, and drops the element. Binds consume
    // what they fetched; the original structure remains. The positional
    // counter advances only on keyless binds.
    fn parse_destructure(&mut self, first: Option<(String, Option<String>)>, line: u32) {
        let mut run: Vec<(String, Option<String>)> = Vec::new();
        if let Some(b) = first {
            self.reject_ext_name(&b.0, line);
            run.push(b);
        }
        while let Some(t2) = self.q.front() {
            match &t2.1 {
                Tok::Destr(n, k) => run.push((n.clone(), k.clone())),
                Tok::DestrDiscard => run.push(("_".to_string(), None)),
                _ => break,
            }
            self.q.pop_front();
        }
        let temp = format!("ufdt{}", self.dtemp_ctr);
        self.dtemp_ctr += 1;
        pi(&mut self.p, Ins::LocalSet(temp.clone()), line);
        let mut slot: i64 = 0;
        for (name, key) in run {
            if name == "_" {
                slot += 1;
                continue;
            }
            if self.macros.contains_key(&name) {
                user_err!("parse", Some(line), "name '{}' collides with a macro — macros take precedence over implicit loads; rename one", name);
            }
            pi(&mut self.p, Ins::LocalGet(temp.clone()), line);
            let keyed = key.is_some();
            match key {
                Some(k) => {
                    let idx = self.p.strings.len();
                    self.p.strings.push(k);
                    pi(&mut self.p, Ins::PushS(idx), line);
                }
                None => pi(&mut self.p, Ins::PushI(slot), line),
            }
            pi(&mut self.p, simple_ins("GET"), line);
            pi(&mut self.p, Ins::LocalSet(name), line);
            pi(&mut self.p, simple_ins("CONSUME"), line);
            if !keyed {
                slot += 1;
            }
        }
    }

    // x++ / x+= expand to an explicit load-add-store run; the scope pass
    // folds the shared forms into AtomicAdd
    fn parse_rmw(&mut self, n: String, global: bool, inc: bool, line: u32) {
        if inc {
            pi(&mut self.p, Ins::PushI(1), line);
        }
        if global {
            pi(&mut self.p, Ins::GetV(n.clone()), line);
        } else {
            pi(&mut self.p, Ins::LocalGet(n.clone()), line);
        }
        pi(&mut self.p, simple_ins("ADD"), line);
        if global {
            pi(&mut self.p, Ins::SetV(n), line);
        } else {
            pi(&mut self.p, Ins::LocalSet(n), line);
        }
    }

    fn parse_import(&mut self, im: Import, line: u32) {
        if !self.caps.cap("ffi.import") {
            user_err!(
                "sandbox",
                Some(line),
                "sandbox: `import c\"{}\"(...)` is disabled — capability `ffi.import` is denied by policy '{}' ({}); raw FFI declarations are only available under a policy that allows them",
                im.name, self.caps.policy_name, self.caps.origin
            );
        }
        if !self.p.imports.iter().any(|x| x.name == im.name) {
            self.p.imports.push(im);
        }
    }

    fn parse_manifest_import(&mut self, im: Import) {
        // imports inside an allowed module's .ufm manifest: loading the
        // module was already gated by the ffi.use module policy
        if !self.p.imports.iter().any(|x| x.name == im.name) {
            self.p.imports.push(im);
        }
    }

    fn parse_use(&mut self, spec: UseSpec, line: u32) {
        let (id, _) = crate::pkg::split_ref(&spec.source);
        if crate::pkg::is_schemed(&id) {
            // packages resolve in the driver against .nk/lock (compile never
            // fetches); recorded here so library embedders can reject them.
            // The optional alias is the package's namespace (`alias:name`).
            self.p.pkg_uses.push((spec, line));
            return;
        }
        if spec.alias.is_some() || spec.policy.is_some() || !spec.allows.is_empty() || !spec.denies.is_empty() {
            user_err!("parse", Some(line), "grant clauses apply to package sources (gh:/https:/path:) — bare `use \"{}\"` loads a local mod", spec.source);
        }
        let n = spec.source;
        if !self.caps.module_allowed(&n) {
            let list = match &self.caps.module_allow {
                Some(l) if !l.is_empty() => format!("; allowed modules: {}", l.join(", ")),
                _ => String::new(),
            };
            user_err!(
                "sandbox",
                Some(line),
                "sandbox: module `use \"{}\"` is denied by policy '{}' ({}){} — add it with `allow-module {}` in an allowed sandbox config, or run under a policy that permits it",
                n, self.caps.policy_name, self.caps.origin, list, n
            );
        }
        if !self.p.uses.contains(&n) {
            self.p.uses.push(n);
        }
    }
    fn parse_extern(&mut self, n: String, line: u32) {
        if !self.caps.cap("ffi.import") {
            user_err!(
                "sandbox",
                Some(line),
                "sandbox: `extern \"{}\"` is disabled — capability `ffi.import` is denied by policy '{}' ({}); extern symbols are only available under a policy that allows them",
                n, self.caps.policy_name, self.caps.origin
            );
        }
        if !self.p.externs.contains(&n) {
            self.p.externs.push(n.clone());
        }
        pi(&mut self.p, Ins::Extern(n), line);
    }

    fn parse_struct(&mut self, n: String, fields: Vec<(String, String)>, line: u32) {
        // v13: obj fields are stored as full Cells (16 bytes: tag +
        // int64 payload), so the layout strides by sizeof(Cell) —
        // 8-byte strides made adjacent fields overlap.
        let mut off = 0i64;
        let mut fs = Vec::new();
        for (fname, fty) in &fields {
            let sz = match type_id(fty) {
                Some(_) => 16,
                None => match self.structs.get(fty) {
                    Some((_, tsz, _)) => *tsz,
                    None => user_err!("parse", Some(line), "STRUCT {}: unknown field type {}", n, fty),
                },
            };
            let align = sz.min(16);
            off = (off + align - 1) / align * align;
            fs.push((fname.clone(), off));
            off += sz;
        }
        let sid = self.structs.len() as i64;
        self.structs.insert(n, (fs, off, sid));
    }

    fn parse_syscall(&mut self, n: usize, line: u32) {
        if !self.caps.cap("raw.syscall") {
            user_err!(
                "sandbox",
                Some(line),
                "sandbox: `_syscall {}` is disabled — capability `raw.syscall` is denied by policy '{}' ({}); syscalls are never available in sandboxed policies",
                n, self.caps.policy_name, self.caps.origin
            );
        }
        pi(&mut self.p, Ins::Sys(n), line)
    }
    fn parse_task(&mut self, name: String, count: Option<i64>, body: Vec<(u32, Tok)>, line: u32) {
        // v10 fanout: count literal 1..64; count > 1 requires exactly
        // one input (checked at RUN where the input is resolved)
        if let Some(c) = count {
            if !(1..=64).contains(&c) {
                user_err!("parse", Some(line), "WEAVE: task {} worker count {} out of range 1..64", name, c);
            }
        }
        // v13: leading binding tokens in the body are the task's input
        // bindings (task name! makes that task's result a parameter)
        let mut inputs: Vec<Param> = Vec::new();
        let mut body: Vec<(u32, Tok)> = body;
        loop {
            match body.first() {
                Some((tl, Tok::LocalSet(nm))) => {
                    self.reject_ext_name(nm, *tl);
                    inputs.push(Param::Local(nm.clone()));
                    body.remove(0);
                }
                Some((_, Tok::SetV(nm))) => {
                    inputs.push(Param::Global(nm.clone()));
                    body.remove(0);
                }
                Some((_, Tok::Discard)) => user_err!("parse", Some(line), "WEAVE: task {} input `_!` needs a task name", name),
                _ => break,
            }
        }
        let skip = format!("__wskip{}", self.weave_ctr);
        self.weave_ctr += 1;
        pi(&mut self.p, Ins::Goto(skip.clone()), line);
        self.p.labels.insert(name.clone(), self.p.ins.len());
        self.p.set_label_line(self.p.ins.len(), line);
        // task bodies are self-contained: their labels are task-local,
        // so two tasks may reuse the same v-names
        let prefix = format!("{}/", name);
        let body = crate::front::merge::prefix_task_labels(body, &prefix);
        // input bindings are emitted reversed (guarded param pops)
        for (k, par) in inputs.iter().rev().enumerate() {
            let pc = self.p.ins.len();
            match par {
                Param::Local(nm) => pi(&mut self.p, Ins::LocalSet(nm.clone()), line),
                Param::Global(nm) => {
                    if !self.p.vars.contains(nm) {
                        self.p.vars.push(nm.clone());
                    }
                    pi(&mut self.p, Ins::SetV(nm.clone()), line);
                }
                Param::Discard => unreachable!(),
            }
            self.p.ins[pc].param_guard = Some(inputs.len() - 1 - k);
        }
        self.q.push_front((line, Tok::TaskEnd(skip)));
        for t in body.into_iter().rev() {
            self.q.push_front(t);
        }
        self.cur_weave.push((name, inputs, count.unwrap_or(1)));
    }

    fn requeue_literal(&mut self, body: Vec<(u32, Tok)>, start: &str, lit: &str, line: u32) {
        let mut lbody = body;
        lbody.push((line, Tok::Ident(lit.to_string())));
        lbody.insert(0, (line, Tok::Ident(start.to_string())));
        for t in lbody.into_iter().rev() {
            self.q.push_front(t);
        }
    }
    // v16 `weave ... save` — end the block and push a Weave value: a
    // Weave struct instance whose "tasks" field is {name -> [fn, inputs,
    // count]} over the DAG-node tasks (function tasks stay plain labels).
    // Editable via the @Weave methods ('w.add / 'w.del / 'w.run / 'w.check).
    fn saved_weave_meta(&self, line: u32) -> Vec<WeaveMeta> {
        let names: Vec<&String> = self.cur_weave.iter().map(|(n, _, _)| n).collect();
        let is_node = self.weave_node_flags();
        let mut meta_of: Vec<usize> = vec![usize::MAX; self.cur_weave.len()];
        let mut rank = 0usize;
        for i in 0..self.cur_weave.len() {
            if is_node[i] {
                meta_of[i] = rank;
                rank += 1;
            }
        }
        let mut metas: Vec<WeaveMeta> = Vec::new();
        for (i, (n, ins, count)) in self.cur_weave.iter().enumerate() {
            if !is_node[i] {
                continue;
            }
            let mut idxs = Vec::new();
            for inp in ins {
                let inp_name = match inp {
                    Param::Local(x) | Param::Global(x) => x,
                    Param::Discard => unreachable!(),
                };
                match names.iter().position(|x| *x == inp_name) {
                    Some(j) => {
                        if !is_node[j] {
                            user_err!("parse", Some(line),
                                "WEAVE: task {} inputs {}, which is a function task — only DAG tasks can be inputs", n, inp_name);
                        }
                        idxs.push(meta_of[j]);
                    }
                    None => user_err!("parse", Some(line), "WEAVE: task {} has unknown input {}", n, inp_name),
                }
            }
            if *count > 1 && idxs.is_empty() {
                user_err!("parse", Some(line), "WEAVE: fanout task {} ({} workers) must have at least one input", n, count);
            }
            metas.push(WeaveMeta {
                name: n.clone(),
                pc: *self.p.labels.get(n).unwrap_or(&0),
                inputs: idxs,
                count: *count,
            });
        }
        metas
    }

    fn parse_wsave(&mut self, line: u32) {
        self.saved_weave = true;
        let names: Vec<String> = self.cur_weave.iter().map(|(n, _, _)| n.clone()).collect();
        let is_node = self.weave_node_flags();
        // validate node inputs (same rule as run)
        for (i, (n, ins, count)) in self.cur_weave.iter().enumerate() {
            if !is_node[i] {
                continue;
            }
            for inp in ins {
                let x = match inp {
                    Param::Local(x) | Param::Global(x) => x,
                    Param::Discard => unreachable!(),
                };
                match names.iter().position(|y| y == x) {
                    Some(j) => {
                        if !is_node[j] {
                            user_err!("parse", Some(line),
                                "WEAVE: task {} inputs {}, which is a function task (it binds non-task parameters) — only DAG tasks can be inputs", n, x);
                        }
                    }
                    None => user_err!("parse", Some(line), "WEAVE: task {} has unknown input {}", n, x),
                }
            }
            if *count > 1 && ins.is_empty() {
                user_err!("parse", Some(line), "WEAVE: fanout task {} ({} workers) must have at least one input", n, count);
            }
        }
        // build the tasks dict: d!; per node: d name [fn ins count] set
        let uid = self.weave_ctr;
        self.weave_ctr += 1;
        let wv = format!("__wv{}", uid);
        let wo = format!("__wo{}", uid);
        pi(&mut self.p, Ins::Simple("op_dict"), line);
        pi(&mut self.p, Ins::LocalSet(wv.clone()), line);
        for (i, (n, ins, count)) in self.cur_weave.iter().enumerate() {
            if !is_node[i] {
                continue;
            }
            pi(&mut self.p, Ins::LocalGet(wv.clone()), line);
            let k = self.p.strings.len();
            self.p.strings.push(n.clone());
            pi(&mut self.p, Ins::PushS(k), line);
            // [fn, inputs, count]
            pi(&mut self.p, Ins::ListStart, line);
            pi(&mut self.p, Ins::PushAddr(n.clone()), line);
            pi(&mut self.p, Ins::ListStart, line);
            for inp in ins {
                let x = match inp {
                    Param::Local(x) | Param::Global(x) => x,
                    Param::Discard => unreachable!(),
                };
                let ik = self.p.strings.len();
                self.p.strings.push(x.clone());
                pi(&mut self.p, Ins::PushS(ik), line);
            }
            pi(&mut self.p, Ins::ListLit, line);
            pi(&mut self.p, Ins::PushI(*count), line);
            pi(&mut self.p, Ins::ListLit, line);
            pi(&mut self.p, Ins::Simple("op_set"), line);
            pi(&mut self.p, Ins::Simple("op_drop"), line);
        }
        // Weave struct instance with the tasks field
        let (_, tsz, sid) = self
            .structs
            .get("Weave")
            .cloned()
            .unwrap_or_else(|| user_err!("parse", Some(line), "WEAVE: the Weave struct is not registered"));
        pi(&mut self.p, Ins::PushI(tsz as i64 | ((sid as i64) << 32)), line);
        pi(&mut self.p, Ins::Simple("op_obj"), line);
        pi(&mut self.p, Ins::LocalSet(wo.clone()), line);
        let fk = self.p.strings.len();
        self.p.strings.push("tasks".to_string());
        pi(&mut self.p, Ins::LocalGet(wo.clone()), line);
        pi(&mut self.p, Ins::PushS(fk), line);
        pi(&mut self.p, Ins::LocalGet(wv.clone()), line);
        pi(&mut self.p, Ins::Simple("op_set"), line);
        pi(&mut self.p, Ins::LocalGet(wo.clone()), line);
        let metas = self.saved_weave_meta(line);
        if let Some(last) = self.p.ins.last_mut() {
            last.weave = Some(metas);
        }
        self.cur_weave.clear();
    }

    // v16 classification: with the `task` keyword gone, every block-level
    // label in a weave block is a task. A task is a DAG **node** iff every
    // leading bind names a sibling task (zero binds = source node); any
    // other bind makes it a **function task** — a plain callable label
    // with parameters, never scheduled.
    fn weave_node_flags(&self) -> Vec<bool> {
        let names: Vec<&String> = self.cur_weave.iter().map(|(n, _, _)| n).collect();
        (0..self.cur_weave.len())
            .map(|i| {
                self.cur_weave[i].1.iter().all(|p| {
                    let x = match p {
                        Param::Local(x) | Param::Global(x) => x,
                        Param::Discard => unreachable!(),
                    };
                    names.contains(&x)
                })
            })
            .collect()
    }

    fn parse_wrun(&mut self, terminal: Option<String>, line: u32) {
        // static DAG checks: inputs must name node tasks in this weave; acyclic
        let names: Vec<&String> = self.cur_weave.iter().map(|(n, _, _)| n).collect();
        let is_node = self.weave_node_flags();
        // node tasks keep their cur_weave index -> metas index mapping: a
        // node's index is its rank among the nodes, fixed by definition
        // order, so it is known for the whole block before any input is
        // resolved — a task may input one defined later (SPEC "Static DAG"
        // names tasks, not positions; the cycle check below still applies)
        let mut meta_of: Vec<usize> = vec![usize::MAX; self.cur_weave.len()];
        let mut rank = 0usize;
        for i in 0..self.cur_weave.len() {
            if is_node[i] {
                meta_of[i] = rank;
                rank += 1;
            }
        }
        let mut metas: Vec<WeaveMeta> = Vec::new();
        for (i, (n, ins, count)) in self.cur_weave.iter().enumerate() {
            if !is_node[i] {
                continue; // function task — callable label, not scheduled
            }
            debug_assert_eq!(meta_of[i], metas.len());
            let mut idxs = Vec::new();
            for inp in ins {
                let inp_name = match inp {
                    Param::Local(x) | Param::Global(x) => x,
                    Param::Discard => unreachable!(),
                };
                match names.iter().position(|x| *x == inp_name) {
                    Some(j) => {
                        if !is_node[j] {
                            user_err!("parse", Some(line),
                                "WEAVE: task {} inputs {}, which is a function task (it binds non-task parameters) — only DAG tasks can be inputs", n, inp_name);
                        }
                        // input indices are metas-space (function tasks excluded)
                        idxs.push(meta_of[j]);
                    }
                    None => user_err!("parse", Some(line), "WEAVE: task {} has unknown input {}", n, inp_name),
                }
            }
            if *count > 1 && idxs.is_empty() {
                user_err!("parse", Some(line), "WEAVE: fanout task {} ({} workers) must have at least one input", n, count);
            }
            metas.push(WeaveMeta { name: n.clone(), pc: *self.p.labels.get(n).unwrap_or(&0), inputs: idxs, count: *count });
        }
        // Kahn topo: cycle check (execution order is the scheduler's job)
        let mut done = vec![false; metas.len()];
        for _ in 0..metas.len() {
            let mut progressed = false;
            for (i, m) in metas.iter().enumerate() {
                if !done[i] && m.inputs.iter().all(|&j| done[j]) {
                    done[i] = true;
                    progressed = true;
                }
            }
            if !progressed {
                break;
            }
        }
        if done.iter().any(|d| !d) {
            user_err!("parse", Some(line), "WEAVE: cycle in task DAG");
        }
        // v13: `run <name>` names a terminal task. Tasks not reachable
        // from the terminal become orphans: they stay in scope (their
        // labels remain callable) but are dropped from the auto-run
        // DAG. The terminal's result is left on the stack after run.
        let mut terminal_idx: Option<usize> = None;
        if let Some(t) = &terminal {
            match names.iter().position(|x| *x == t) {
                Some(i) => {
                    if !is_node[i] {
                        user_err!("parse", Some(line), "WEAVE: run names {}, a function task — only a DAG task can be the terminal", t);
                    }
                    terminal_idx = Some(meta_of[i]);
                }
                None => user_err!("parse", Some(line), "WEAVE: run names unknown task {}", t),
            }
        }
        if let Some(ti) = terminal_idx {
            // reverse BFS from the terminal over input edges
            let mut reachable = vec![false; metas.len()];
            reachable[ti] = true;
            let mut changed = true;
            while changed {
                changed = false;
                for (i, m) in metas.iter().enumerate() {
                    if !reachable[i] {
                        continue;
                    }
                    for &j in &m.inputs {
                        if !reachable[j] {
                            reachable[j] = true;
                            changed = true;
                        }
                    }
                }
            }
            let mut kept: Vec<usize> = (0..metas.len()).filter(|&i| reachable[i]).collect();
            // move the terminal last so the codegen pushes its result
            kept.retain(|&i| i != ti);
            kept.push(ti);
            let mut remap = vec![0usize; metas.len()];
            for (k, &i) in kept.iter().enumerate() {
                remap[i] = k;
            }
            let mut metas2: Vec<WeaveMeta> = Vec::new();
            for &i in &kept {
                let m = &metas[i];
                metas2.push(WeaveMeta {
                    name: m.name.clone(),
                    pc: m.pc.clone(),
                    inputs: m.inputs.iter().map(|&j| remap[j]).collect(),
                    count: m.count,
                });
            }
            metas = metas2;
        }
        if !metas.is_empty() {
            for m in &metas {
                if !self.p.vars.contains(&m.name) {
                    self.p.vars.push(m.name.clone());
                }
            }
            pi(&mut self.p, Ins::Weave(metas), line);
        }
        self.cur_weave.clear();
    }

    // v16 anonymous label (`:` / `':`). The body is the following tokens
    // through the matching depth-0 `ret` (ret is load-bearing: it closes
    // the body and must sit on the same line). The fn cell is pushed at the
    // collection site; the body ins are hoisted to the end of the stream,
    // so a callback consumer written right after stays adjacent to the
    // PushAddr and keeps the inline fast path + continuation semantics.
    fn parse_anon(&mut self, call: bool, line: u32) {
        let name = format!("__q{}", self.anon_ctr);
        self.anon_ctr += 1;
        let mut body: Vec<(u32, Tok)> = Vec::new();
        let mut depth: i32 = 1;
        let mut closed = false;
        while let Some((ln, t)) = self.q.pop_front() {
            match &t {
                Tok::AnonDef | Tok::AnonCall => {
                    depth += 1;
                    body.push((ln, t));
                }
                Tok::Op("RET") => {
                    depth -= 1;
                    body.push((ln, t));
                    if depth == 0 {
                        // the closing ret is bare — the value is already on
                        // the stack (the anon idiom); unlike a label body
                        // (where ret precedes a label def), main-flow code
                        // follows here and must not be absorbed as an
                        // operand
                        if ln != line {
                            user_err!(
                                "parse",
                                Some(line),
                                "anonymous body must close with `ret` on the same line — name a label for a multi-line body"
                            );
                        }
                        closed = true;
                        break;
                    }
                }
                Tok::LabelDef(_) | Tok::Entry => {
                    user_err!(
                        "parse",
                        Some(ln),
                        "labels cannot be defined inside an anonymous body — define it outside and reference it by name"
                    );
                }
                _ => body.push((ln, t)),
            }
        }
        if !closed {
            user_err!(
                "parse",
                Some(line),
                "anonymous body must end with `ret` — the body runs to end of input without one"
            );
        }
        pi(&mut self.p, Ins::PushAddr(name.clone()), line);
        if call {
            pi(&mut self.p, simple_ins("FNAPPLY"), line);
        }
        self.hoisted_anon.push((name, body));
    }

    fn parse_label_def(&mut self, n: String, line: u32) {
        let mut n = n;
        let mut was_method = false;
        if let Some(tname) = self.pending_method.take() {
            was_method = true;
            if self.pending_pub {
                user_err!("parse", Some(line), "@{} {}: methods are send-only — `pub` has no effect; drop it", tname, n);
            }
            let tk = method_typekey(&tname, self.structs)
                .unwrap_or_else(|| user_err!("parse", Some(line), "@{}: unknown type for a method — declare the struct first or use a type keyword (list, dict, str, …)", tname));
            if self.p.methods.iter().any(|(t, m, _)| *t == tk && *m == fnv64(&n)) {
                user_err!("parse", Some(line), "duplicate method {} on {} — one implementation per (type, name)", n, tname);
            }
            // the method's label lives in the type's namespace (Type.name):
            // dots cannot appear in identifiers, so methods never collide
            // with ordinary labels, and the name is unspellable in source —
            // method code is reachable only through send
            let mangled = format!("{}.{}", tname, n);
            self.p.methods.push((tk, fnv64(&n), mangled.clone()));
            n = mangled;
        }
        self.p.labels.insert(n.clone(), self.p.ins.len());
        self.p.set_label_line(self.p.ins.len(), line);
        if self.pending_pub {
            self.p.pubs.push(n.clone());
            self.pending_pub = false;
        }
        if let Some(x) = self.pending_export.take() {
            self.p.exports.push((x, n));
        }
        // v13: consume a leading run of binding tokens as parameter
        // declarations (name! / ^name! / _!). Bindings are emitted as
        // instructions in REVERSE order so the first declared binding
        // pops the first cell the caller pushed (the caller's stack
        // holds the args in push order, last on top).
        let mut params: Vec<Param> = Vec::new();
        while let Some(t2) = self.q.front() {
            match &t2.1 {
                Tok::LocalSet(name) => {
                    self.reject_ext_name(name, t2.0);
                    params.push(Param::Local(name.clone()));
                    self.q.pop_front();
                }
                Tok::SetV(name) => {
                    params.push(Param::Global(name.clone()));
                    self.q.pop_front();
                }
                Tok::Discard => {
                    params.push(Param::Discard);
                    self.q.pop_front();
                }
                _ => break,
            }
        }
        if !params.is_empty() {
            self.p.label_mut(self.p.ins.len()).params = params.clone();
        }
        // v16.1 methods bind the receiver to the FIRST declared parameter
        // (Python `self`): the receiver sits on top of the stack at entry,
        // so it is emitted first, then the remaining parameters reversed
        // (they bind the caller's arguments in push order). Ordinary
        // labels keep the v13 convention (reversed emission, first
        // declared binds the deepest cell).
        let order: Vec<&Param> = if was_method && !params.is_empty() {
            let mut o: Vec<&Param> = params[1..].iter().rev().collect();
            o.insert(0, &params[0]);
            o
        } else {
            params.iter().rev().collect()
        };
        for (k, par) in order.into_iter().enumerate() {
            let pc = self.p.ins.len();
            match par {
                Param::Local(name) => pi(&mut self.p, Ins::LocalSet(name.clone()), line),
                Param::Global(name) => {
                    if !self.p.vars.contains(name) {
                        self.p.vars.push(name.clone());
                    }
                    pi(&mut self.p, Ins::SetV(name.clone()), line);
                }
                Param::Discard => pi(&mut self.p, Ins::Simple("op_drop"), line),
            }
            // guard offset: the k-th pop (0-based emission order)
            // pops only when the caller left (arity - k) cells; see
            // the guard in gen.rs
            self.p.ins[pc].param_guard = Some(params.len() - 1 - k);
        }
    }
    fn parse_ident(&mut self, n: String, line: u32) {
        if n == "@flush" {
            pi(&mut self.p, Ins::Flush, line);
        } else if n == "@liststart" {
            pi(&mut self.p, Ins::ListStart, line);
        } else if n == "@dictstart" {
            pi(&mut self.p, Ins::DictStart, line);
        } else if n == "@listlit" {
            pi(&mut self.p, Ins::ListLit, line);
        } else if n == "@dictlit" {
            pi(&mut self.p, Ins::DictLit, line);
        } else if let Some(rest) = n.strip_prefix("@sizeof:") {
            if let Some(id) = type_id(rest) {
                pi(&mut self.p, Ins::PushI(if id == 3 || id == 21 { 1 } else { 8 }), line);
            } else if let Some((_, tsz, _)) = self.structs.get(rest) {
                pi(&mut self.p, Ins::PushI(*tsz), line);
            } else {
                user_err!("parse", Some(line), "SIZEOF: unknown type {}", rest);
            }
        } else if let Some(rest) = n.strip_prefix("@offset:") {
            let parts: Vec<&str> = rest.splitn(2, '.').collect();
            if parts.len() != 2 {
                user_err!("parse", Some(line), "OFFSET needs Struct.field, got {}", rest);
            }
            let (fs, _, _) = self.structs
                .get(parts[0])
                .unwrap_or_else(|| user_err!("parse", Some(line), "OFFSET: unknown struct {}", parts[0]));
            let off = fs
                .iter()
                .find(|(f, _)| f == parts[1])
                .unwrap_or_else(|| user_err!("parse", Some(line), "OFFSET: no field {} in {}", parts[1], parts[0]));
            pi(&mut self.p, Ins::PushI(off.1), line);
        } else if let Some(rest) = n.strip_prefix("@objsize:") {
            let (_, tsz, sid) = self.structs
                .get(rest)
                .unwrap_or_else(|| user_err!("parse", Some(line), "OBJ: unknown struct {}", rest));
            // size in low 32 bits, struct id above (op_obj splits them)
            pi(&mut self.p, Ins::PushI(tsz | (sid << 32)), line);
        } else if let Some(rest) = n.strip_prefix("@cast:") {
            let (_, _, sid) = self.structs
                .get(rest)
                .unwrap_or_else(|| user_err!("parse", Some(line), "CAST: unknown struct {}", rest));
            pi(&mut self.p, Ins::PushI(1000 + sid), line);
        } else if let Some(body) = self.macros.get(&n).cloned() {
            self.expand_depth += 1;
            if self.expand_depth > 1024 {
                user_err!("parse", Some(line), "macro expansion too deep (recursive macro?)");
            }
            for t2 in body.into_iter().rev() {
                self.q.push_front(t2);
            }
        } else if let Some(op) = self.ext_op(&n) {
            // an extension's word: gated like a core op, lowered to its helper
            let (helper, cap) = (op.def.helper, op.def.caps);
            if let Some(cap) = cap {
                gate_cap(&n, cap, cap, self.caps, line);
            }
            // `push-source-name`: the op takes the name of the variable the
            // preceding instruction stored or loaded, as a string operand
            if crate::ext::takes_source_name(helper) {
                let name = match self.p.ins.last().map(|r| &r.op) {
                    Some(Ins::LocalSet(n) | Ins::LocalGet(n) | Ins::SetV(n) | Ins::GetV(n) | Ins::IncLocal(n) | Ins::AddLocal(n)) => Some(n.clone()),
                    _ => None,
                };
                let Some(name) = name else {
                    user_err!("parse", Some(line), "`{}` needs a named value — put a store or a load right before it (an anonymous expression has no name to publish)", n);
                };
                let idx = self.p.strings.len();
                self.p.strings.push(name);
                pi(&mut self.p, Ins::PushS(idx), line);
            }
            pi(&mut self.p, Ins::Simple(helper), line);
        } else if let Some(op) = self.ext.as_ref().and_then(|(all, _)| all.lookup_any(&n)) {
            // an extension's word in a file that does not `use` it
            user_err!("parse", Some(line), "'{}' is an op of extension \"{}\" — add `use \"{}\"` to this file", n, op.ext, op.ext);
        } else if is_reserved(&n) {
            user_err!("parse", Some(line), "'{}' is a reserved word (opcode mnemonic)", n);
        } else {
            // v15: a bare name is an implicit variable load
            pi(&mut self.p, Ins::LocalGet(n), line);
        }
    }
}

// v13: every label body must end with `ret` (a path that falls off the end
// of a label is a compile error). Bodies consisting only of break/cont are
// loop-exit continuations and are exempt; internal weave-skip regions end
// with a Goto and are exempt (no user code may end a body with a jump).
fn check_label_bodies_end_with_ret(p: &Program) {
    let mut pcs: Vec<(String, usize)> = p.labels.iter().map(|(n, &pc)| (n.clone(), pc)).collect();
    pcs.sort_by_key(|(_, pc)| *pc);
    for (i, (name, pc)) in pcs.iter().enumerate() {
        // internal weave-skip labels are not user bodies
        if name.starts_with("__wskip") {
            continue;
        }
        let end = pcs.get(i + 1).map(|(_, e)| *e).unwrap_or(p.ins.len());
        if end <= *pc {
            continue; // empty label (alias)
        }
        let last = end - 1;
        if std::env::var("UF_DEBUG_PARSE").is_ok() {
            eprintln!("retcheck label={} pc={} end={} lastins={:?}", name, pc, end, p.op(last));
        }
        // Terminating instructions never fall off the end: ret returns,
        // break/cont unwind a loop, Goto jumps, and if_else transfers to
        // one of two bodies. if/while/for fall through on some path, so a
        // body may not end with them.
        match &p.ins[last].op {
            Ins::Ret | Ins::Break | Ins::Cont | Ins::Goto(_) | Ins::IfElse => {}
            _ => user_err!(
                "parse",
                Some(p.ins[last].line),
                "label '{}': body must end with `ret` — falling off the end of a label is a v13 compile error",
                name
            ),
        }
    }
}

// v10: break/cont outside a loop are compile errors. A "function" here is
// the instruction region starting at a label used as a code address
// (CALL/ADDR/weave task entry); a loop is a FOR/WHILE whose body address
// is a compile-time-known PushAddr. break/cont must textually appear in a
// loop body (nested quotation bodies have their own labels, so nested
// loops resolve to the innermost body as required).
fn check_loop_exits_in_loop(p: &Program) {
    let mut entries: std::collections::HashSet<usize> = std::collections::HashSet::new();
    let mut loop_bodies: std::collections::HashSet<usize> = std::collections::HashSet::new();
    let resolve = |l: &String| -> Option<usize> { p.labels.get(l).copied() };
    for (i, ins) in p.ops().enumerate() {
        match ins {
            Ins::Call(l) => {
                if let Some(t) = resolve(l) {
                    entries.insert(t);
                }
            }
            Ins::PushAddr(l) => {
                // A PushAddr that directly feeds a control-flow op
                // (if/ifelse/while/for) is a continuation of the current
                // body, not a new function entry: it runs in the caller's
                // frame, so break/cont inside it bind to the caller's
                // loop. Everything else (stored/computed addresses)
                // starts a new entry.
                let feeds_cf = match p.op(i + 1) {
                    Some(Ins::If) | Some(Ins::IfElse) | Some(Ins::For) | Some(Ins::While) => true,
                    Some(Ins::PushAddr(_)) => {
                        matches!(p.op(i + 2), Some(Ins::While) | Some(Ins::IfElse))
                    }
                    _ => false,
                };
                if !feeds_cf {
                    if let Some(t) = resolve(l) {
                        entries.insert(t);
                    }
                }
            }
            Ins::Weave(ms) => {
                for m in ms {
                    entries.insert(m.pc);
                }
            }
            Ins::For => {
                if i > 0 {
                    if let Ins::PushAddr(l) = &p.ins[i - 1].op {
                        if let Some(t) = resolve(l) {
                            loop_bodies.insert(t);
                        }
                    }
                }
            }
            Ins::While => {
                if i > 0 {
                    if let Ins::PushAddr(l) = &p.ins[i - 1].op {
                        if let Some(t) = resolve(l) {
                            loop_bodies.insert(t);
                        }
                    }
                }
                if i > 1 {
                    if let Ins::PushAddr(l) = &p.ins[i - 2].op {
                        if let Some(t) = resolve(l) {
                            loop_bodies.insert(t);
                        }
                    }
                }
            }
            _ => {}
        }
    }
    let mut cur_fn: Option<usize> = None;
    for (i, ins) in p.ops().enumerate() {
        if entries.contains(&i) || loop_bodies.contains(&i) {
            cur_fn = Some(i);
        }
        if matches!(ins, Ins::Break | Ins::Cont) {
            let ok = match cur_fn {
                Some(f) => loop_bodies.contains(&f),
                None => false,
            };
            if !ok {
                user_err!("parse", Some(p.ins[i].line), "{} outside a loop (compile error)",
                    if matches!(ins, Ins::Break) { "break" } else { "cont" });
            }
        }
    }
}

// v16: a bare label name is its callable (implicit fn load). Rewritten at
// TU-parse time so label-body checks, loop-exit attribution, and the merge
// all see the fn reference. Body-scoped param binds shadow (a weave task's
// inputs bind task names: `task c: a! b!` with tasks a and b), and a label
// name may not also be a variable — one name, one meaning.
fn rewrite_label_refs(p: &mut Program) {
    // this TU's shared declarations: top-level prefix assignments
    let first_label = p.labels.values().copied().min().unwrap_or(p.ins.len());
    let mut shared_decls: std::collections::HashSet<String> = std::collections::HashSet::new();
    for pc in 0..first_label.min(p.ins.len()) {
        if let Ins::LocalSet(n) = &p.ins[pc].op {
            if p.ins[pc].param_guard.is_none() {
                shared_decls.insert(n.clone());
            }
        }
    }
    let mut label_pcs: Vec<usize> = p.labels.values().copied().collect();
    label_pcs.sort_unstable();
    label_pcs.dedup();
    // body-scoped param names: a read inside a body whose params bind the
    // name resolves to the frame slot, not the callable
    let mut body_params: HashMap<usize, std::collections::HashSet<String>> = HashMap::new();
    for (pc, _) in p.ins.iter().enumerate().filter(|(_, r)| r.param_guard.is_some()) {
        if let Some(Ins::LocalSet(n)) = p.op(pc) {
            let body = label_pcs.iter().filter(|&&l| l <= pc).max().copied().unwrap_or(0);
            body_params.entry(body).or_default().insert(n.clone());
        }
    }
    for i in 0..p.ins.len() {
        let (is_read, name) = match &p.ins[i].op {
            Ins::LocalGet(n) => (true, n.clone()),
            Ins::LocalSet(n) | Ins::IncLocal(n) | Ins::AddLocal(n) => (false, n.clone()),
            _ => continue,
        };
        if !p.labels.contains_key(&name) {
            continue;
        }
        let body = label_pcs.iter().filter(|&&l| l <= i).max().copied().unwrap_or(0);
        let shadowed = body_params
            .get(&body)
            .map(|ps| ps.contains(&name))
            .unwrap_or(false);
        if shadowed && !matches!(p.ins[i].op, Ins::LocalSet(_)) {
            continue; // frame-slot read/update inside the binding body
        }
        if shadowed && matches!(p.ins[i].op, Ins::LocalSet(_)) && p.ins[i].param_guard.is_none() {
            // a non-param re-assignment of a param name that is also a label
            user_err!(
                "parse",
                Some(p.ins[i].line),
                "name collision: '{}' is both a label and a variable — rename one (a label name may only be read, as its callable)",
                name
            );
        }
        if p.ins[i].param_guard.is_some() {
            continue; // the param bind itself (task input / label param)
        }
        if is_read {
            if shared_decls.contains(&name) {
                user_err!(
                    "parse",
                    Some(p.ins[i].line),
                    "name collision: '{}' is both a label and a shared variable — rename one (a bare read of a label name pushes its callable)",
                    name
                );
            }
            p.ins[i].op = Ins::PushAddr(name);
        } else {
            user_err!(
                "parse",
                Some(p.ins[i].line),
                "name collision: '{}' is both a label and a variable — rename one (a label name may only be read, as its callable)",
                name
            );
        }
    }
}

pub fn parse(toks: Vec<(u32, Tok)>, structs: &mut StructMap, caps: &Caps) -> Program {
    parse_with_ext(toks, structs, caps, None, &[])
}

/// [`parse`] with the extensions the file `use`s: `all` is every loaded
/// extension of the program, `tu` the indices (into `all.list`) this file
/// names, in its `use` order.
pub fn parse_with_ext<'a>(
    toks: Vec<(u32, Tok)>,
    structs: &mut StructMap,
    caps: &Caps,
    all: Option<&'a crate::ext::Extensions>,
    tu: &'a [usize],
) -> Program {
    // v16: the Weave struct is built in — `weave ... save` constructs
    // instances and the @Weave methods dispatch on its struct id
    if !structs.contains_key("Weave") {
        let sid = structs.len();
        // Like parse_struct's other fields, `tasks` is a full 16-byte Cell
        // at offset 0. The old hard-coded offset 8 made the field extend
        // past the 16-byte object and hid the tasks map from reflection.
        structs.insert("Weave".to_string(), (vec![("tasks".to_string(), 0)], 16, sid as i64));
    }
    let mut ctx = ParseCtx {
        p: Program::empty(),
        q: toks.into(),
        macros: HashMap::new(),
        structs,
        caps,
        dtemp_ctr: 0,
        pending_export: None,
        pending_pub: false,
        pending_method: None,
        weave_ctr: 0,
        cur_weave: Vec::new(),
        expand_depth: 0,
        anon_ctr: 0,
        hoisted_anon: Vec::new(),
        weave_methods_done: false,
        saved_weave: false,
        ext: all.map(|all| (all, tu)),
    };
    ctx.run();
    // one name, one meaning: a label may not take an extension op's word
    if let Some((all, tu)) = ctx.ext {
        let hits: Vec<(String, u32, String)> = ctx
            .p
            .labels
            .iter()
            .filter_map(|(n, &pc)| all.lookup(tu, n.rsplit(':').next().unwrap_or(n)).map(|op| (n.clone(), ctx.p.line_of(pc), op.ext.clone())))
            .collect();
        for (n, line, ext) in hits {
            user_err!("parse", Some(line), "name collision: '{}' is both a label and an op of extension \"{}\" — rename the label (one name, one meaning)", n, ext);
        }
    }
    let mut p = ctx.p;
    p.file_names = vec![p.modname.clone().unwrap_or_else(|| "main".to_string())];
    let named: Vec<(String, usize)> = p.labels.iter().map(|(n, &pc)| (n.clone(), pc)).collect();
    for (n, pc) in &named {
        let meta = p.label_mut(*pc);
        if meta.name.is_none() {
            meta.name = Some(n.clone());
        }
    }
    rewrite_label_refs(&mut p);
    check_label_bodies_end_with_ret(&p);
    check_loop_exits_in_loop(&p);
    // Note: resolve_locals is deferred to merge_tus, where all TU offsets
    // are finalized. Calling it here would produce per-TU slot IDs and frame
    // sizes that are invalidated when instructions are offset during merge.
    p
}

/// The helper an op lowers to — one registry lookup (`ops::OPS[slot]`).
pub fn simple_ins(name: &'static str) -> Ins {
    match crate::lex::op_index(name).filter(|&i| !crate::ops::OPS[i].helper.is_empty()) {
        Some(i) => Ins::Simple(crate::ops::OPS[i].helper),
        None => panic!("no helper for {}", name),
    }
}

// ---------------- strict label-call arity (v13.1) ----------------
// Fixed-effect table for the ops the macro above can't express cleanly.
pub fn helper_effect(h: &str) -> Option<(i64, i64)> {
    if h == "op_uruk_apply" { return Some((2, 1)); }
    crate::ops::by_helper(h).and_then(|d| d.effect)
}


#[cfg(test)]
mod tests {
    use super::*;
    use crate::front::arity::check_label_arity;
    use crate::front::merge::merge_tus;
    use crate::front::strict::check_strictness;

    // the single-TU pipeline the driver and compile_js run: parse, then the
    // post-merge passes (labels are module-mangled by the merge)
    fn parse_src(src: &str) -> Program {
        try_parse_src(src).expect("the merge pass accepts this program")
    }

    // `parse_src` with the merge pass's diagnostic as a value (lex and
    // parse errors still panic, so those tests catch the panic)
    fn try_parse_src(src: &str) -> Result<Program, crate::diag::Diagnostic> {
        let caps = Caps::unrestricted();
        let mut structs: StructMap = HashMap::new();
        let tu = parse(lex_source(src), &mut structs, &caps);
        merge_tus(vec![tu], &["main".to_string()], &[false])
    }

    // Label-placement independence: a body may end in `if_else` or a loop
    // exit instead of a `ret` (SPEC "Return values and stack draining"). The
    // hoist scan must find that end — otherwise it ran into the next label,
    // bailed, and a labels-first program started inside its first label.
    #[test]
    fn hoist_ends_a_body_at_a_transfer() {
        let pc_of = |p: &Program, name: &str| -> usize {
            p.labels.iter().find(|(k, _)| k.as_str() == name || k.ends_with(&format!(":{name}"))).map(|(_, v)| *v).unwrap()
        };
        let p = parse_src("sign: n!\n  n 0 gt pos neg if_else\npos: ret 1\nneg: ret -1\n5 'sign print\nret\n");
        assert!(matches!(p.ins[0].op, Ins::PushI(5)) && matches!(p.ins[3].op, Ins::Ret), "main is hoisted to pc 0: {:?}", p.ops().collect::<Vec<_>>());
        assert_eq!(pc_of(&p, "sign"), 4);
        assert_eq!(pc_of(&p, "neg"), 14, "neg's `ret` stays its own instead of absorbing main's code");
        assert!(matches!(p.ins[17].op, Ins::Ret), "{:?}", p.ops().collect::<Vec<_>>());
        // a loop-exit continuation ends at `break` when another label follows
        let p = parse_src("b: n 1 add n! consume break\nc: ret 0\n0 n!\n1 c b while\nret\n");
        assert!(matches!(p.ins[0].op, Ins::PushI(0)), "{:?}", p.ops().collect::<Vec<_>>());
        // mid-body transfers are not ends: statements resume after them
        let p = parse_src("f: n!\n  n 3 gt skip go if_else\n  n print\n  ret\ngo: ret 0\nskip: ret 1\n1 'f\nret\n");
        assert!(matches!(p.ins[0].op, Ins::PushI(1)) && matches!(p.ins[2].op, Ins::Ret), "{:?}", p.ops().collect::<Vec<_>>());
    }

    // Label-placement independence holds when the main flow uses an
    // anonymous function. The hoist scan used to bail out on one, leaving a
    // labels-first queue untouched: execution began inside the first label
    // and its `ret` absorbed the main flow's first tokens.
    #[test]
    fn hoist_steps_over_anonymous_functions() {
        let p = parse_src("dbl:\n  ret 5 5 add\n3 : k! k 1 add print ret for\nret\n");
        assert!(matches!(p.ins[0].op, Ins::PushI(3)), "main is hoisted to pc 0: {:?}", p.ops().take(6).collect::<Vec<_>>());
        let dbl = p.labels["main:dbl"];
        assert!(dbl > 0 && matches!(p.ins[dbl].op, Ins::Flush), "the label body sits behind main");
        let r#for = p.ops().position(|i| matches!(i, Ins::For)).unwrap();
        assert!(r#for < dbl, "the for belongs to main, before the hoisted label");
        // a label body between two anonymous functions, and an anonymous
        // function that applies another one
        let p = parse_src("dbl:\n  ret 5 5 add\n: 1 ret consume\ntriple:\n  ret 3 3 mul\n: 2 ret consume\n[3] ': triple ret print\nret\n");
        assert!(matches!(p.ins[0].op, Ins::PushAddr(_)), "{:?}", p.ops().take(4).collect::<Vec<_>>());
        assert!(p.labels["main:dbl"] > 0 && p.labels["main:triple"] > p.labels["main:dbl"]);
    }

    #[test]
    fn parses_minimal_program() {
        let caps = Caps::unrestricted();
        let mut structs = StructMap::new();
        let p = parse(lex_source("entry:\n  3 4 add print\n  ret\n"), &mut structs, &caps);
        assert_eq!(p.entry_label.as_deref(), Some("entry"));
        assert_eq!(p.labels.get("entry"), Some(&0), "entry label must sit at pc 0");
        assert_eq!(p.ins.len(), 5);
        assert!(matches!(p.ins[0].op, Ins::PushI(3)));
        assert!(matches!(p.ins[1].op, Ins::PushI(4)));
        assert!(matches!(p.ins[2].op, Ins::Simple("op_add")));
        assert!(matches!(p.ins[3].op, Ins::Simple("op_print")));
        assert!(matches!(p.ins[4].op, Ins::Ret));
        assert_eq!(p.ins.iter().map(|r| r.line).collect::<Vec<_>>(), vec![2, 2, 2, 2, 3]);
    }

    // SPEC "Static DAG": a node input names a node task in the same weave
    // block — its position in the block does not matter. The input indices
    // were resolved while later tasks were still unnumbered, so a task
    // inputting one defined later (every cycle does) indexed with the
    // unset sentinel and panicked instead of compiling or reporting.
    #[test]
    fn weave_task_may_input_a_task_defined_later() {
        let p = parse_src("weave\n  a: b!\n    ret b\n  b:\n    ret 2\nrun a\nprint\nret\n");
        let metas = p.ops().find_map(|i| if let Ins::Weave(m) = i { Some(m.clone()) } else { None }).expect("the weave lowers to one instruction");
        let task = |suffix: &str| metas.iter().position(|m| m.name.ends_with(suffix)).unwrap_or_else(|| panic!("task {} in {:?}", suffix, metas.iter().map(|m| &m.name).collect::<Vec<_>>()));
        let (a, b) = (task("__a"), task("__b"));
        assert!(metas.iter().all(|m| m.inputs.iter().all(|&j| j < metas.len())), "every input index names a task: {:?}", metas);
        assert_eq!(metas[a].inputs, [b], "a inputs b, the node defined after it");
        assert!(metas[b].inputs.is_empty());
    }

    #[test]
    fn weave_cycle_is_a_parse_diagnostic() {
        let d = crate::diag::catch_diag(|| {
            parse_src("weave\n  a: b!\n    ret 1\n  b: a!\n    ret 2\nrun a\nprint\nret\n");
        });
        assert_eq!(d.stage, "parse");
        assert_eq!(d.line, Some(1));
        assert_eq!(d.message, "WEAVE: cycle in task DAG");
    }

    #[test]
    fn label_arity_error_is_a_parse_diagnostic() {
        let mut p = parse_src("entry:\n  'big\n  ret\nbig: n!\n  ret n\n");
        specialize_builtin_sends(&mut p);
        let d = check_label_arity(&p).err().expect("an under-bound call is rejected");
        assert_eq!(d.stage, "parse");
        assert_eq!(d.line, Some(2));
        assert_eq!(
            d.message,
            "label 'main:big' declares 1 parameter(s) (n) but the call site leaves only 0 value(s) on the stack (missing 1) — missing arguments are no longer filled with null; provide all arguments or declare fewer bindings"
        );
    }

    #[test]
    fn label_arity_accepts_a_satisfied_call() {
        let mut p = parse_src("entry:\n  5 'dbl ret\ndbl: n!\n  ret n n add\n");
        specialize_builtin_sends(&mut p);
        check_label_arity(&p).expect("a satisfied call passes");
    }

    // ---- static scope guarantees (SPEC "Names, labels, and variables") ----
    // Reading a name that is never assigned anywhere is a compile error —
    // in a label body and in the main straight-line alike.

    #[test]
    fn scope_rejects_never_assigned_read_in_label_body() {
        let d = try_parse_src("entry:\n  x print\n  ret\n").err().expect("the scope pass rejects this program");
        assert_eq!(d.stage, "parse");
        assert!(d.message.contains("x' is read but never assigned anywhere"), "{}", d.message);
    }

    #[test]
    fn scope_rejects_never_assigned_read_at_top_level() {
        let d = try_parse_src("x print\nentry:\n  ret\n").err().expect("the scope pass rejects this program");
        assert_eq!(d.stage, "parse");
        assert!(d.message.contains("x' is read but never assigned anywhere"), "{}", d.message);
    }

    // ---- v16 anonymous functions ----
    #[test]
    fn anon_parses_to_pushaddr_and_hoisted_body() {
        let p = parse_src("[1 2 3] : 2 mul ret array_map\nret\n");
        let pa = p.ops().position(|i| matches!(i, Ins::PushAddr(l) if l.contains("__q"))).unwrap();
        assert!(matches!(p.ins[pa + 1].op, Ins::Simple(_)), "consumer follows the fn ref");
        let (_lbl, pc) = p.labels.iter().find(|(n, _)| n.contains("__q")).map(|(n, &pc)| (n.clone(), pc)).unwrap();
        assert!(matches!(p.ins[pc].op, Ins::PushI(2)), "hoisted body starts with the collected ops");
        assert!(matches!(p.ins[pc + 1].op, Ins::Simple("op_mul")));
        assert!(matches!(p.ins[pc + 2].op, Ins::Ret), "body ends with the collected ret");
    }

    #[test]
    fn anon_call_lowers_to_apply() {
        let p = parse_src("[3 4] ': add ret\n");
        assert!(p.ops().any(|i| matches!(i, Ins::Simple("op_apply"))));
        assert!(p.ops().any(|i| matches!(i, Ins::PushAddr(l) if l.contains("__q"))));
    }

    #[test]
    fn anon_missing_ret_is_an_error() {
        let d = crate::diag::catch_diag(|| {
            parse_src("1 : 2 mul\n");
        });
        assert!(d.message.contains("anonymous body must end with `ret`"), "{}", d.message);
    }

    #[test]
    fn anon_multiline_body_is_an_error() {
        let d = crate::diag::catch_diag(|| {
            parse_src("1 : 2 mul\n  ret\nret\n");
        });
        assert!(d.message.contains("same line"), "{}", d.message);
    }

    #[test]
    fn anon_label_def_inside_body_is_an_error() {
        let d = crate::diag::catch_diag(|| {
            parse_src("1 : h: 2 ret ret\nret\n");
        });
        assert!(d.message.contains("labels cannot be defined inside an anonymous body"), "{}", d.message);
    }

    // ---- v16 dynamic calls ('x on a variable holding a fn cell) ----
    #[test]
    fn call_on_var_rewrites_to_load_and_op_call() {
        let p = parse_src("0 f!\n3 4 'f\nret\n");
        let i = p.ops().position(|x| matches!(x, Ins::Simple("op_call"))).expect("op_call");
        assert!(matches!(p.ins[i - 1].op, Ins::GetV(_) | Ins::LocalGetI(_)), "load precedes the call");
        assert!(matches!(p.ins[i + 1].op, Ins::Ret));
    }

    #[test]
    fn call_on_label_stays_a_static_call() {
        let p = parse_src("3 4 'add2\nret\nadd2: a! b!\n  ret a b add\n");
        assert!(p.ops().any(|x| matches!(x, Ins::Call(l) if l.ends_with("add2"))));
        assert!(!p.ops().any(|x| matches!(x, Ins::Simple("op_call"))));
    }

    #[test]
    fn call_rewrite_does_not_shift_late_labels() {
        // regression: the 'f rewrite inserts an instruction mid-stream; a
        // label defined after the call site must still point at its body
        let p = parse_src("0 f!\n3 4 'f\nret\nhelper: a! b!\n  ret a b add\n");
        let (lbl, pc) = p.labels.iter().find(|(n, _)| n.ends_with("helper")).map(|(n, &pc)| (n.clone(), pc)).unwrap();
        assert!(
            matches!(p.ins[pc].op, Ins::LocalSet(_) | Ins::LocalSetI(_)),
            "label {} must point at its param bind, got {:?}",
            lbl, p.ins[pc].op
        );
        // the param binds (reversed), body ops, then its ret — all within
        // the label's own region
        assert!(p.ins[pc..pc + 8].iter().any(|r| matches!(r.op, Ins::Ret)), "body must end in ret");
    }

    // Using a body's local from another body is a compile error (the bodies
    // are distinct frames; the write would not alias).
    #[test]
    fn scope_rejects_cross_body_local_read() {
        let d = try_parse_src("entry:\n  1 y!\n  'other\n  ret\nother:\n  y print\n  ret\n").err().expect("the scope pass rejects this program");
        assert_eq!(d.stage, "parse");
        assert!(d.message.contains("name collision: 'y'"), "{}", d.message);
    }

    // Params bind frame slots: reads inside the owning body resolve; the
    // same name bound as a param in two bodies is legal (per-invocation
    // slots); continuation chains share their invokers frame.
    #[test]
    fn scope_accepts_param_binds_and_continuation_chains() {
        parse_src(
            "entry:\n  5 fbody for\n  0 c b while\n  ret\n\
             fbody: k!\n  k 1 eq p q if_else\n  ret 0\n\
             p:\n  k print\n  ret 0\n\
             q: ret 1\n\
             c: ret 1\n\
             b: ret 0\n",
        ); // must not panic
    }

    // ---- static arity guarantees (SPEC "Label parameters") ----
    // The check must fire in BOTH label orders: a caller body that follows
    // a parameter-declaring label must not inherit its arity.

    #[test]
    fn label_arity_error_fires_with_callee_defined_first() {
        let mut p = parse_src("add2: a! b!\n  ret a b add\nentry:\n  3 'add2\n  print\n  ret\n");
        specialize_builtin_sends(&mut p);
        let d = check_label_arity(&p).err().expect("an under-bound call is rejected");
        assert_eq!(d.stage, "parse");
        assert_eq!(
            d.message,
            "label 'main:add2' declares 2 parameter(s) (a b) but the call site leaves only 1 value(s) on the stack (missing 1) — missing arguments are no longer filled with null; provide all arguments or declare fewer bindings"
        );
    }

    #[test]
    fn label_arity_error_fires_with_callee_defined_first_zero_args() {
        let mut p = parse_src("add2: a! b!\n  ret a b add\nentry:\n  'add2\n  ret\n");
        specialize_builtin_sends(&mut p);
        let d = check_label_arity(&p).err().expect("an under-bound call is rejected");
        assert_eq!(d.stage, "parse");
        assert!(
            d.message.contains("declares 2 parameter(s) (a b) but the call site leaves only 0 value(s)"),
            "{}",
            d.message
        );
    }

    #[test]
    fn label_arity_accepts_satisfied_call_with_callee_first() {
        let mut p = parse_src("add2: a! b!\n  ret a b add\nentry:\n  3 4 'add2\n  print\n  ret\n");
        specialize_builtin_sends(&mut p);
        check_label_arity(&p).expect("a satisfied call passes");
    }

    // Structured ops pass their values implicitly: a callback body may not
    // declare more bindings than the callback provides.
    #[test]
    fn label_arity_rejects_underbound_filter_callback() {
        let mut p = parse_src("[1 2 3] big filter\nret\nbig: a! b!\n  ret 1\n");
        specialize_builtin_sends(&mut p);
        let d = check_label_arity(&p).err().expect("an under-bound call is rejected");
        assert_eq!(d.stage, "parse");
        assert!(
            d.message.contains("declares 2 parameter(s) (a b) but the `filter` callback provides only 1 value(s)"),
            "{}",
            d.message
        );
    }

    #[test]
    fn label_arity_rejects_underbound_spawn_body() {
        let mut p = parse_src("entry:\n  w spawn\n  ret\nw: x!\n  ret x\n");
        specialize_builtin_sends(&mut p);
        let d = check_label_arity(&p).err().expect("an under-bound call is rejected");
        assert_eq!(d.stage, "parse");
        assert!(
            d.message.contains("declares 1 parameter(s) (x) but the `spawn` callback provides only 0 value(s)"),
            "{}",
            d.message
        );
    }

    #[test]
    fn label_arity_accepts_for_body_binding() {
        let mut p = parse_src("entry:\n  5 fbody for\n  ret\nfbody: k!\n  k print\n  ret 0\n");
        specialize_builtin_sends(&mut p);
        check_label_arity(&p).expect("a satisfied call passes");
    }

    // ---- SPEC guarantee fixtures: every normative "is a compile error"
    // sentence about scope and arity, as an executable table so spec and
    // implementation cannot drift apart silently. (name, source, expected
    // message substring, expect_error)
    #[test]
    fn spec_scope_and_arity_guarantee_fixtures() {
        let fixtures: &[(&str, &str, &str, bool)] = &[
            (
                "never-assigned read in a label body",
                "entry:\n  x print\n  ret\n",
                "is read but never assigned anywhere",
                true,
            ),
            (
                "never-assigned read in the main straight-line",
                "x print\nentry:\n  ret\n",
                "is read but never assigned anywhere",
                true,
            ),
            (
                "using a bodys local from another body",
                "entry:\n  1 y!\n  'other\n  ret\nother:\n  y print\n  ret\n",
                "name collision: 'y'",
                true,
            ),
            (
                "name assigned in two distinct bodies",
                "entry:\n  1 v!\n  'other\n  ret\nother:\n  2 v!\n  ret\n",
                "is assigned in 2 distinct bodies",
                true,
            ),
            (
                "call site leaves fewer values than declared arity (callee first)",
                "add2: a! b!\n  ret a b add\nentry:\n  3 'add2\n  ret\n",
                "but the call site leaves only 1 value(s)",
                true,
            ),
            (
                "call site leaves fewer values than declared arity (caller first)",
                "entry:\n  'big\n  ret\nbig: n!\n  ret n\n",
                "but the call site leaves only 0 value(s)",
                true,
            ),
            (
                "callback declares more bindings than the op provides",
                "[1 2 3] big filter\nret\nbig: a! b!\n  ret 1\n",
                "but the `filter` callback provides only 1 value(s)",
                true,
            ),
            (
                "satisfied call, callee first (no error)",
                "add2: a! b!\n  ret a b add\nentry:\n  3 4 'add2\n  print\n  ret\n",
                "",
                false,
            ),
            (
                "for-body index binding (no error)",
                "entry:\n  5 fbody for\n  ret\nfbody: k!\n  k print\n  ret 0\n",
                "",
                false,
            ),
            (
                "param reads inside the owning body (no error)",
                "entry:\n  7 'big\n  print\n  ret\nbig: n!\n  ret n\n",
                "",
                false,
            ),
        ];
        for (name, src, needle, expect_err) in fixtures {
            if *expect_err {
                // the diagnostic comes back from whichever pass rejects it:
                // the scope errors from the merge, the rest from the arity check
                let d = match try_parse_src(src) {
                    Err(d) => d,
                    Ok(mut p) => {
                        specialize_builtin_sends(&mut p);
                        check_label_arity(&p).err().expect("fixture {:?}: expected an arity error")
                    }
                };
                assert_eq!(d.stage, "parse", "fixture {:?}: wrong stage", name);
                assert!(
                    d.message.contains(needle),
                    "fixture {:?}: message {:?} lacks {:?}",
                    name,
                    d.message,
                    needle
                );
            } else {
                // no diagnostic expected: a user_err panic fails the test
                let mut p = parse_src(src);
                specialize_builtin_sends(&mut p);
                check_label_arity(&p).expect("a fixture marked error-free passes");
            }
        }
    }

    #[test]
    fn strictness_accepts_non_coercing_uses_and_erases_markers() {
        // slices of comp/tests/t17_strict.n (s1, s2): explicit conversion and
        // structural_equal accept strict values; `loose` clears before arithmetic
        let mut p = parse_src(
            "entry:\n  5 strict x!\n  x 5 structural_equal print\n  \"41\" strict parse_int loose 1 add print\n  ret\n",
        );
        check_strictness(&mut p).expect("explicit conversion passes");
        assert!(
            !p.ops().any(|i| matches!(i, Ins::Strict | Ins::Loose)),
            "the strictness pass must erase the compile-time markers"
        );
    }

    #[test]
    fn strictness_rejects_implicit_coercion() {
        let mut p = parse_src("entry:\n  3 strict 4 add print\n  ret\n");
        let d = check_strictness(&mut p).err().expect("an implicit coercion is rejected");
        assert_eq!(d.stage, "parse");
        assert_eq!(d.line, Some(2));
        assert_eq!(
            d.message,
            "strict: a strict value cannot be implicitly coerced by `add` — convert explicitly (parse_int/parse_float/format_int/format_float, structural_equal), or apply `loose` first"
        );
        // a strict value held in a variable names the variable in the message
        let mut p = parse_src("entry:\n  5 strict x!\n  x 4 add print\n  ret\n");
        let d = check_strictness(&mut p).err().expect("an implicit coercion is rejected");
        assert!(
            d.message.ends_with(" (value of variable 'x')"),
            "provenance suffix missing: {}",
            d.message
        );
    }
}
