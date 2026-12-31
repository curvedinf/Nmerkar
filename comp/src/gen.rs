use crate::ast::*;
use crate::prelude::PRELUDE;
use crate::user_err;
use std::collections::HashMap;
use crate::compute::GpuPlan;

/// Codegen switches — values, not process state, so `gen` is a function of
/// its arguments and one process can compile many programs (unit tests run
/// in parallel) without cross-talk.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct GenOptions {
    /// `--debug`: no register caching, crash-dump metadata emitted
    pub debug: bool,
    /// `--profile`: per-label cost centers
    pub profile: bool,
    /// `--coverage`: per-label hit counts
    pub coverage: bool,
}

impl GenOptions {
    /// The runtime's profiling mode: 0 off, 1 `--profile`, 2 `--coverage`.
    pub fn prof_mode(self) -> i8 {
        (self.profile as i8) | ((self.coverage as i8) << 1)
    }
}

// v13.1 strict arity: the runtime die call for a guarded param pop at
// instruction pc (the message is `front::arity::guard_die_text`, shared with
// the JavaScript target).
fn sb_die_expr(p: &Program, pc: usize) -> String {
    format!("die(\"{}\")", crate::front::arity::guard_die_text(p, pc))
}

// ---------------- codegen ----------------
pub fn c_type(t: &str) -> &'static str {
    match t {
        "int" => "int64_t",
        "float" => "double",
        "ptr" | "handle" => "void*",
        "byte" => "char",
        "bool" => "_Bool",
        "void" => "void",
        _ => user_err!("gen", None, "unknown C type {}", t),
    }
}

// Return type used in the generated extern function-pointer declaration.
// Nmerkar cells are 64-bit, but a libc function declared `->int` returns a C
// int (32-bit) in eax; declaring the pointer with C `int` makes the call
// site sign-extend the result into the 64-bit cell (e.g. fgetc's EOF).
pub fn c_retty(t: &str) -> &'static str {
    match t {
        "int" => "int",
        "float" => "double",
        "ptr" | "handle" => "void*",
        "byte" => "char",
        "bool" => "_Bool",
        "void" => "void",
        _ => user_err!("gen", None, "unknown C type {}", t),
    }
}

pub fn c_escape(s: &str) -> String {
    let mut o = String::new();
    for c in s.chars() {
        match c {
            '\\' => o.push_str("\\\\"),
            '"' => o.push_str("\\\""),
            '\n' => o.push_str("\\n"),
            '\t' => o.push_str("\\t"),
            '\r' => o.push_str("\\r"),
            '\0' => o.push_str("\\0"),
            c if (c as u32) < 0x20 => o.push_str(&format!("\\x{:02x}", c as u32)),
            c => o.push(c),
        }
    }
    o
}

// ---------------- basic-block stack virtualization with type specialization (v11) ----------
// Within a straight-line block, stack pushes/pops become C locals instead of
// traffic on the runtime ds. The virtual stack is flushed (spilled to the real
// ds, in order) before any instruction that is a jump target, transfers control,
// or otherwise needs the real stack. All fused operations go through the
// same uf_c* helpers the op_* functions use, so tag/float semantics are
// unchanged.
//
// Type specialization: each virtual stack entry carries an inferred type
// (Float, Int, or Unknown). When both operands of an arithmetic op are known,
// the codegen emits raw C double/int64_t arithmetic — no Cell tag checks,
// no branches. This lets the C compiler keep values in SSE registers and
// vectorize loops, matching C++ performance for numeric kernels.

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum VType {
    Float,
    Int,
    FloatArr, // marks a local holding a float-typed array handle
    IntArr,   // marks a local holding an int-typed array handle
    Unknown,
}

#[derive(Clone)]
pub struct VEntry {
    pub expr: String,  // C expression (e.g. "t0" or "t0.i" or a raw double)
    pub ty: VType,
}

pub fn vpop(e: &mut String, vs: &mut Vec<VEntry>, n: &mut usize) -> VEntry {
    if let Some(t) = vs.pop() {
        t
    } else {
        let t = format!("t{}", *n);
        *n += 1;
        e.push_str(&format!("Cell {}=pop(cx);", t));
        VEntry { expr: t, ty: VType::Unknown }
    }
}
pub fn vpush(e: &mut String, vs: &mut Vec<VEntry>, n: &mut usize, init: &str, ty: VType) -> VEntry {
    let t = format!("t{}", *n);
    *n += 1;
    e.push_str(&format!("{} {}={};", c_type_of(ty), t, init));
    vs.push(VEntry { expr: t.clone(), ty });
    VEntry { expr: t, ty }
}
// Emit a Cell-typed push (for backward compatibility with ops that expect Cell)
pub fn vpush_cell(e: &mut String, vs: &mut Vec<VEntry>, n: &mut usize, init: &str) -> VEntry {
    vpush(e, vs, n, init, VType::Unknown)
}

fn c_type_of(ty: VType) -> &'static str {
    match ty {
        VType::Float => "double",
        VType::Int => "int64_t",
        VType::FloatArr | VType::IntArr | VType::Unknown => "Cell",
    }
}

// Extract the C expression to read a value from a VEntry for Cell-context ops
fn cell_of(v: &VEntry) -> String {
    match v.ty {
        VType::Unknown | VType::FloatArr | VType::IntArr => v.expr.clone(),
        VType::Float => format!("uf_mkf({})", v.expr),
        VType::Int => format!("uf_mki({})", v.expr),
    }
}

// Result type of a binary op given operand types
fn result_type(a: VType, b: VType) -> VType {
    match (a, b) {
        (VType::Float, VType::Float) => VType::Float,
        (VType::Int, VType::Int) => VType::Int,
        (VType::Float, VType::Int) | (VType::Int, VType::Float) => VType::Float,
        _ => VType::Unknown,
    }
}

// If the expression is a constant integer literal "NLL" where N is a power of 2,
// return the shift amount. Used for strength-reducing division/modulo.
fn parse_const_pow2(s: &str) -> Option<u32> {
    let s = s.trim_end_matches("LL");
    let n: i64 = s.parse().ok()?;
    if n > 0 && (n & (n - 1)) == 0 {
        Some(n.trailing_zeros())
    } else {
        None
    }
}

// An expression is "simple" if it has no parens: a single identifier, literal,
// or array subscript. Simple expressions can be safely inlined into compound
// expressions without creating a C temp variable, letting cc see constants and
// strength-reduce (e.g. (x / 2LL) -> (x >> 1)).
fn is_simple_expr(s: &str) -> bool {
    !s.contains('(') && !s.contains(')')
}

// Push a binary-op result: inline (no temp) when both operands are simple,
// otherwise materialize as a temp variable as before.
fn vpush_cond(e: &mut String, vs: &mut Vec<VEntry>, n: &mut usize,
              result: String, ty: VType, a_expr: &str, b_expr: &str) {
    if is_simple_expr(a_expr) && is_simple_expr(b_expr) {
        vs.push(VEntry { expr: result, ty });
    } else {
        vpush(e, vs, n, &result, ty);
    }
}

// C expression reading a VEntry as a double, converting if needed.
// Unknown cells go through uf_f (tag dispatch: float bits / int -> double).
fn f64_expr(v: &VEntry) -> String {
    match v.ty {
        VType::Float => v.expr.clone(),
        VType::Int => format!("((double)({}))", v.expr),
        _ => format!("uf_f({})", v.expr),
    }
}

// Inference-only result type (used by the type pre-pass, never by codegen):
// comparisons always yield Int; in arithmetic a float operand forces float
// semantics at runtime (float dominates); bitwise ops require both Int.
fn infer_bin_type(h: &str, a: VType, b: VType) -> VType {
    match h {
        "op_lt" | "op_gt" | "op_lte" | "op_gte" | "op_eq" | "op_shr" => VType::Int,
        "op_and" | "op_or" | "op_xor" => {
            if a == VType::Int && b == VType::Int { VType::Int } else { VType::Unknown }
        }
        _ => match (a, b) {
            // v13.1: arithmetic is polymorphic (arrays/matrices dispatch at
            // runtime), so an Unknown operand forces an Unknown result —
            // typing it Float would miscompile the handle as a double.
            (VType::Float, VType::Float) | (VType::Float, VType::Int) | (VType::Int, VType::Float) => VType::Float,
            (VType::Int, VType::Int) => VType::Int,
            _ => VType::Unknown,
        },
    }
}

// vcache: deferred variable stores — (var name, temp, dirty). Within a
// block, SetV writes only the cache and GetV reads from it; dirty temps are
// stored back to their globals at flush time. Distinct var globals cannot
// alias each other, so deferring/reordering the stores is unobservable
// inside the block.

// vcache: deferred variable stores — (var name, temp, dirty). Within a
// block, SetV writes only the cache and GetV reads from it; dirty temps are
// stored back to their globals at flush time. Distinct var globals cannot
// alias each other, so deferring/reordering the stores is unobservable
// inside the block.
pub fn vflush(e: &mut String, vs: &mut Vec<VEntry>, vc: &mut Vec<(String, String, bool)>) {
    for (v, t, d) in vc.drain(..) {
        if d {
            e.push_str(&format!("var_{}={};", v, t));
        }
    }
    for t in vs.drain(..) {
        match t.ty {
            VType::Unknown | VType::FloatArr | VType::IntArr => e.push_str(&format!("pushc(cx,{});", t.expr)),
            VType::Float => e.push_str(&format!("pushf(cx,{});", t.expr)),
            VType::Int => e.push_str(&format!("pushi(cx,{});", t.expr)),
        }
    }
}
// v12 boundary discard: write back dirty variable caches and drop unbound values.
pub fn vdiscard(e: &mut String, vs: &mut Vec<VEntry>, vc: &mut Vec<(String, String, bool)>) {
    for (v, t, d) in vc.drain(..) {
        if d {
            e.push_str(&format!("var_{}={};", v, t));
        }
    }
    vs.clear();
}

pub fn plab(prefix: &str, i: usize) -> String {
    if prefix.is_empty() {
        format!("L_{}", i)
    } else {
        format!("{}L{}", prefix, i)
    }
}

// The C label a PushAddr of target pc `t` would emit in the current emission
// window — in-window targets of a nested copy get the copy's prefix, all
// others the standalone depth-0 label (same rule as the Ins::PushAddr arm).
fn addr_lab(start: usize, end: usize, prefix: &str, t: usize) -> String {
    if t >= start && t < end && !prefix.is_empty() {
        plab(prefix, t)
    } else {
        plab("", t)
    }
}


// v16: re-materialized callback references push fn cells (arity + name ride
// the interned record, same as the Ins::PushAddr arm)
fn fn_meta(p: &Program, pc: usize) -> (usize, String) {
    let ar = p.param_count(pc);
    let nm = p.name_opt(pc)
        .unwrap_or_else(|| format!("pc{}", pc));
    (ar, nm)
}

// v13: the data-stack pointer a body's guarded param pops compare against —
// the caller's saved sp (the just-pushed cs entry), or the outline's own
// pre-arg pointer, or 0 at the top level.
fn param_base(prefix: &str) -> &'static str {
    if prefix.starts_with("OB") {
        "_osp"
    } else {
        "(cx->csp>0?cx->rsps[cx->csp-1]:0)"
    }
}

// guard expression for the k-th reversed param pop: fires only while the
// caller's stack still holds cells above base + (arity-1-k)
fn base_off(base: &str, off: usize) -> String {
    if off > 0 {
        format!("{}+{}", base, off)
    } else {
        base.to_string()
    }
}

// A FOR body starting at instruction `bs` is inlinable if its terminating
// RET is the first RET in the range (no early returns) and no internal jump
// leaves the range. Returns the exclusive end (= the RET's index).
pub fn for_body_range(ins: &[Instr], bs: usize) -> Option<usize> {
    let mut j = bs;
    while j < ins.len() {
        if matches!(ins[j].op, Ins::Ret) {
            return Some(j);
        }
        j += 1;
    }
    None
}
pub fn inlinable_for(p: &Program, bs: usize, be: usize) -> bool {
    for (_j, ins) in p.ops().enumerate().take(be).skip(bs) {
        match ins {
            Ins::Ret => return false,
            _ => {}
        }
    }
    true
}

// A label whose body (up to its first RET) is only BREAK/CONT is a trivial
// loop-exit continuation: `cond 'exit if` can be compiled as a direct
// conditional break/cont with no code-address push and no indirect jump.
pub fn trivial_loop_exit(p: &Program, l: &str) -> bool {
    match p.labels.get(l) {
        Some(&tb) => match for_body_range(&p.ins, tb) {
            Some(tbe) => tbe > tb && (tb..tbe).all(|k| matches!(p.ins[k].op, Ins::Break | Ins::Cont)),
            None => false,
        },
        None => false,
    }
}

/// True when the TU can run another thread that writes shared vars (spawn /
/// weave / shell_stream). Shared-var loop hoisting is then off: a spin-wait
/// on a flag must seqlock-read every iteration.
fn tu_has_threads(p: &Program) -> bool {
    /* Uruk runs request, worker, scheduler and supervisor threads even when
       the program contains no explicit spawn/weave. A shared flag read in a
       loop condition must therefore be seqlock-read every iteration. */
    if p.uruk.is_some() { return true; }
    p.ops().any(|ins| match ins {
        Ins::Weave(_) => true,
        Ins::Simple(h) if *h == "op_spawn" || *h == "op_shp" => true,
        _ => false,
    })
}

/// Instruction indices reachable from `seeds` by following PushAddr/Call/Goto
/// into the target label's body (up to its `ret`). Used so a loop with
/// if_else/while still hoists shared vars that no reachable path writes.
fn reachable_from(p: &Program, seeds: impl IntoIterator<Item = usize>) -> std::collections::HashSet<usize> {
    let mut ins_set: std::collections::HashSet<usize> = std::collections::HashSet::new();
    let mut work: Vec<usize> = Vec::new();
    for i in seeds {
        if ins_set.insert(i) { work.push(i); }
    }
    let mut qi = 0;
    while qi < work.len() {
        let i = work[qi];
        qi += 1;
        let target = match &p.ins[i].op {
            Ins::PushAddr(l) | Ins::Call(l) | Ins::Goto(l) => p.labels.get(l).copied(),
            _ => None,
        };
        if let Some(bs) = target {
            if let Some(be) = for_body_range(&p.ins, bs) {
                for j in bs..be {
                    if ins_set.insert(j) { work.push(j); }
                }
            }
        }
    }
    ins_set
}

fn reachable_has_opaque_write(p: &Program, ins_set: &std::collections::HashSet<usize>) -> bool {
    ins_set.iter().any(|&i| matches!(
        p.ins[i].op,
        Ins::CallExt(_) | Ins::Sys(_) | Ins::Weave(_) | Ins::Send
    ))
}

/// Shared vars GetV'd in `ks` and never SetV/AtomicAdd'd there. Snapshotting
/// them once at loop entry is unobservable in the body (this thread does not
/// write the cell; element stores go through the hoisted handle). Only used
/// in sequential TUs — see tu_has_threads.
fn shared_readonly_in(p: &Program, ks: impl IntoIterator<Item = usize>) -> Vec<String> {
    let mut reads: std::collections::HashSet<String> = std::collections::HashSet::new();
    let mut writes: std::collections::HashSet<String> = std::collections::HashSet::new();
    for k in ks {
        match &p.ins[k].op {
            Ins::GetV(n) => { reads.insert(n.clone()); }
            Ins::SetV(n) | Ins::AtomicAdd(n, _) => { writes.insert(n.clone()); }
            _ => {}
        }
    }
    let mut v: Vec<String> = reads.into_iter().filter(|n| !writes.contains(n)).collect();
    v.sort();
    v
}

/// Shared Int/Float vars written in `ks`. Sequential TUs can keep them in C
/// locals for the loop and write the cell back once at exit — the seqlock is
/// unobservable with no other threads, and Int/Float cells are not GC roots.
fn shared_written_scalars_in(
    p: &Program,
    ks: impl IntoIterator<Item = usize>,
    shared_types: &HashMap<String, VType>,
) -> Vec<String> {
    let mut writes: std::collections::HashSet<String> = std::collections::HashSet::new();
    for k in ks {
        match &p.ins[k].op {
            Ins::SetV(n) | Ins::AtomicAdd(n, _) => {
                if matches!(shared_types.get(n), Some(VType::Int) | Some(VType::Float)) {
                    writes.insert(n.clone());
                }
            }
            _ => {}
        }
    }
    let mut v: Vec<String> = writes.into_iter().collect();
    v.sort();
    v
}

/// True when `ks` can jump to a body that is not inlined as C, so a
/// register/shared-scalar cache would miss stores. Nested inlined
/// while/for/if and their PushAddr operands are not escaping — they emit
/// into the same C locals. Break/Cont land on the loop's K_WE writeback.
fn range_has_escaping_ctl(
    p: &Program,
    ks: impl IntoIterator<Item = usize>,
    inline_whiles: &HashMap<usize, (usize, usize, usize, usize)>,
    inline_fors: &HashMap<usize, (usize, usize)>,
    inline_ifs: &HashMap<usize, (usize, usize, usize, usize)>,
) -> bool {
    ks.into_iter().any(|k| match &p.ins[k].op {
        Ins::Call(_) | Ins::CallExt(_) | Ins::Sys(_) |
        Ins::Weave(_) | Ins::Send | Ins::Goto(_) => true,
        Ins::While => !inline_whiles.contains_key(&k),
        Ins::For => !inline_fors.contains_key(&k),
        Ins::If | Ins::IfElse => !inline_ifs.contains_key(&k),
        Ins::PushAddr(_) => {
            match p.op(k + 1) {
                Some(Ins::If) | Some(Ins::IfElse) => !inline_ifs.contains_key(&(k + 1)),
                Some(Ins::While) => !inline_whiles.contains_key(&(k + 1)),
                Some(Ins::For) => !inline_fors.contains_key(&(k + 1)),
                Some(Ins::PushAddr(_)) => match p.op(k + 2) {
                    Some(Ins::While) => !inline_whiles.contains_key(&(k + 2)),
                    Some(Ins::IfElse) => !inline_ifs.contains_key(&(k + 2)),
                    Some(Ins::For) => !inline_fors.contains_key(&(k + 2)),
                    _ => true,
                },
                _ => true,
            }
        }
        Ins::Simple(h) => *h == "op_ffold" || *h == "op_fsplit",
        _ => false,
    })
}

fn emit_shared_mut_hoists(
    e: &mut String,
    names: &[String],
    shared_types: &HashMap<String, VType>,
    shared_hoist: &mut HashMap<String, (String, VType)>,
    owned: &mut Vec<(String, String, VType)>,
    tag: &str,
) {
    for name in names {
        if shared_hoist.contains_key(name) { continue; }
        let ty = shared_types.get(name).copied().unwrap_or(VType::Unknown);
        let cell = format!("_shm{}_{}", tag, name);
        match ty {
            VType::Int => {
                e.push_str(&format!("int64_t {}=uf_i(uf_sh_get(&var_{}));\n", cell, name));
                shared_hoist.insert(name.clone(), (cell.clone(), VType::Int));
                owned.push((name.clone(), cell, VType::Int));
            }
            VType::Float => {
                e.push_str(&format!("double {}=uf_f(uf_sh_get(&var_{}));\n", cell, name));
                shared_hoist.insert(name.clone(), (cell.clone(), VType::Float));
                owned.push((name.clone(), cell, VType::Float));
            }
            _ => {}
        }
    }
}

fn emit_shared_mut_writeback(e: &mut String, owned: &[(String, String, VType)]) {
    for (name, expr, ty) in owned {
        match ty {
            VType::Int => e.push_str(&format!("uf_sh_set(&var_{},uf_mki({}));", name, expr)),
            VType::Float => e.push_str(&format!("uf_sh_set(&var_{},uf_mkf({}));", name, expr)),
            _ => {}
        }
    }
}

/// Hoist raw element pointers for IntArr/FloatArr locals that are not
/// reassigned in `ks` (non-moving GC: the Cell slot keeps the object rooted).
fn hoist_local_arr_ptrs(
    p: &Program,
    ks: impl IntoIterator<Item = usize>,
    local_types: &HashMap<usize, VType>,
    arr_ptr: &mut HashMap<String, String>,
) {
    let ks: Vec<usize> = ks.into_iter().collect();
    let mut reassigned: std::collections::HashSet<usize> = std::collections::HashSet::new();
    for &k in &ks {
        if let Ins::LocalSetI(id) = &p.ins[k].op { reassigned.insert(*id); }
    }
    for &k in &ks {
        if let Ins::LocalGetI(id) = &p.ins[k].op {
            if reassigned.contains(id) { continue; }
            let slot = format!("cx->locals[cx->local_base+{}]", id);
            if arr_ptr.contains_key(&slot) { continue; }
            let key = p.ins[k].body * 1000000 + id;
            match local_types.get(&key).copied() {
                Some(VType::FloatArr) => { arr_ptr.insert(slot, format!("_af{}", id)); }
                Some(VType::IntArr) => { arr_ptr.insert(slot, format!("_ai{}", id)); }
                _ => {}
            }
        }
    }
}

fn emit_shared_hoists(
    e: &mut String,
    names: &[String],
    shared_types: &HashMap<String, VType>,
    shared_hoist: &mut HashMap<String, (String, VType)>,
    arr_ptr: &mut HashMap<String, String>,
    tag: &str,
) {
    for name in names {
        if shared_hoist.contains_key(name) { continue; }
        let ty = shared_types.get(name).copied().unwrap_or(VType::Unknown);
        let cell = format!("_sh{}_{}", tag, name);
        match ty {
            VType::Int => {
                e.push_str(&format!("int64_t {}=uf_i(uf_sh_get(&var_{}));\n", cell, name));
                shared_hoist.insert(name.clone(), (cell, VType::Int));
            }
            VType::Float => {
                e.push_str(&format!("double {}=uf_f(uf_sh_get(&var_{}));\n", cell, name));
                shared_hoist.insert(name.clone(), (cell, VType::Float));
            }
            VType::IntArr => {
                e.push_str(&format!("Cell {}=uf_sh_get(&var_{});\n", cell, name));
                let ptr = format!("_shpi{}_{}", tag, name);
                e.push_str(&format!("int64_t* {}=(int64_t*)uf_data((Hdr*)({}).i);\n", ptr, cell));
                shared_hoist.insert(name.clone(), (cell.clone(), VType::IntArr));
                arr_ptr.insert(cell, ptr);
            }
            VType::FloatArr => {
                e.push_str(&format!("Cell {}=uf_sh_get(&var_{});\n", cell, name));
                let ptr = format!("_shpf{}_{}", tag, name);
                e.push_str(&format!("double* {}=(double*)uf_data((Hdr*)({}).i);\n", ptr, cell));
                shared_hoist.insert(name.clone(), (cell.clone(), VType::FloatArr));
                arr_ptr.insert(cell, ptr);
            }
            _ => {
                e.push_str(&format!("Cell {}=uf_sh_get(&var_{});\n", cell, name));
                shared_hoist.insert(name.clone(), (cell, VType::Unknown));
            }
        }
    }
}

fn arr_ptr_cdecl(name: &str, expr: &str) -> String {
    if name.starts_with("_ai") || name.starts_with("_shpi") {
        format!("int64_t* {}=(int64_t*)uf_data((Hdr*)({}).i);\n", name, expr)
    } else {
        format!("double* {}=(double*)uf_data((Hdr*)({}).i);\n", name, expr)
    }
}

/// Everything codegen reads for one program: the instruction stream, the
/// analysis tables, the options, and the compute plan. Built once per
/// `gen()`; every instruction range is emitted against it.
struct Emitter<'a> {
    p: &'a Program,
    targets: &'a std::collections::HashSet<usize>,
    inline_fors: &'a HashMap<usize, (usize, usize)>,
    inline_ffolds: &'a HashMap<usize, (usize, usize)>,
    inline_whiles: &'a HashMap<usize, (usize, usize, usize, usize)>,
    inline_ifs: &'a HashMap<usize, (usize, usize, usize, usize)>,
    outlined_bodies: &'a HashMap<usize, (usize, usize)>,
    suppress: &'a std::collections::HashSet<usize>,
    ext_idx: &'a HashMap<&'a str, usize>,
    numeric: &'a std::collections::HashSet<usize>,
    shared_types: &'a HashMap<String, VType>,
    local_types: &'a HashMap<usize, VType>,
    opts: GenOptions,
    /// continuation-body labels whose multi-value `ret` must not build a list
    discard_ret: Option<&'a std::collections::HashSet<usize>>,
    gpu: &'a GpuPlan,
}

/// One instruction range being emitted — the part recursion varies. A nested
/// range (inlined loop, outlined body) gets its own label prefix, register
/// cache, and depth.
#[derive(Clone, Copy)]
struct Scope<'a> {
    start: usize,
    end: usize,
    /// "" at the top level; a per-inlining rename otherwise, so the copy's
    /// internal jumps stay local to it
    prefix: &'a str,
    depth: usize,
    reg: &'a HashMap<usize, (String, VType)>,
    arr_ptr: &'a HashMap<String, String>,
    shared_hoist: &'a HashMap<String, (String, VType)>,
    suppress_flush: bool,
}

// Emit instructions [start, end) as C — used for the top level, for outlined
// bodies, and recursively for inlined FOR/WHILE/IF bodies (as renamed copies
// so their internal jumps stay local to the copy).
fn emit_range(o: &mut String, em: &Emitter, s: &Scope) {
    // what this loop itself reads; each instruction family binds its own view
    // of `em` and `s` (see the emit_* functions below)
    let p = em.p;
    let targets = em.targets;
    let suppress = em.suppress;
    let prof_mode = em.opts.prof_mode();
    let Scope { start, end, prefix, suppress_flush, .. } = *s;
    let mut vstack: Vec<VEntry> = Vec::new();
    let mut vcache: Vec<(String, String, bool)> = Vec::new();
    let mut vtmp = 0usize;
    // v13: saved literal-start ds pointers, as (start pc, temp number) — the
    // pairing itself is static (`Instr::lit_start`); this only remembers which
    // C temp holds each open start's saved pointer
    let mut lit_starts: Vec<(usize, usize)> = Vec::new();
    // trace switch, read once (it used to be re-read for every instruction)
    let debug_emit = std::env::var("NK_DEBUG_EMIT").is_ok();
    for (i, ins) in p.ops().enumerate().take(end).skip(start) {
        let mut e = String::new();
        if debug_emit && prefix.starts_with("F54") {
            eprintln!("[emit {}] {:?}", i, ins);
        }
        if i > start && targets.contains(&i) {
            vdiscard(&mut e, &mut vstack, &mut vcache);
        }
        // C labels must precede statements, not declarations (Clang 10).
        // cx->site marks the instruction in flight so die()/dbg can report
        // its source line (the table is uf_sites in the prelude).
        e.push_str(&format!("{}:; cx->site={}; ", plab(prefix, i), i));
        // --profile/--coverage: tick the cost center at every label body head
        if prof_mode != 0 && p.name_opt(i).is_some() {
            e.push_str(&format!("if(uf_prof_on)uf_prof_t({}); ", i));
        }
        if suppress.contains(&i) {
            // PushAddr feeding an inlined FOR: the address is compile-time
            // known, so the push is elided entirely.
            o.push_str(&e);
            continue;
        }
        // fused compute (GPU task kernel / elementwise region) at this instruction
        emit_fused_compute(&mut e, i, em, s, &mut vstack, &mut vcache);
        match ins {
            Ins::PushI(_) | Ins::PushF(_) | Ins::PushS(_) | Ins::PushAddr(_) => emit_literal(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp),
            Ins::Simple(_) => emit_simple(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp),
            Ins::For | Ins::While | Ins::Break | Ins::Cont => emit_loops(&mut e, i, ins, em, s, &mut vstack, &mut vcache),
            Ins::If | Ins::IfElse => emit_branch(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp),
            Ins::Call(_) | Ins::Ret | Ins::Goto(_) | Ins::Send | Ins::Weave(_) | Ins::CallExt(_) | Ins::Sys(_) | Ins::Extern(_) => emit_call(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp),
            Ins::SetV(_) | Ins::GetV(_) | Ins::AtomicAdd(..) | Ins::LocalSetI(_) | Ins::LocalGetI(_) | Ins::LocalSet(_) | Ins::LocalGet(_) => emit_var(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp),
            Ins::Flush | Ins::DictStart | Ins::ListStart | Ins::ListLit | Ins::DictLit => emit_container(&mut e, i, ins, em, s, &mut vstack, &mut vcache, &mut vtmp, &mut lit_starts),
            // no code: erased placeholders and erased strictness markers
            Ins::Nop | Ins::Strict | Ins::Loose | Ins::IncLocal(_) | Ins::AddLocal(_) | Ins::IncGlobal(_) | Ins::AddGlobal(_) => {}
        };
        o.push_str(&e);
    }
    // end of range: make the ds/var state exact for whoever follows
    let mut e = String::new();
    if prefix.is_empty() {
        // v12 top-level: auto-discard any unbound values left on the stack
        vdiscard(&mut e, &mut vstack, &mut vcache);
    } else if suppress_flush {
        // Inlined register-cached loop body: values left on the vstack are
        // provably dead (the loop's `cx->sp=_sp0` discards them right after),
        // so skip the ds pushes entirely. Dirty var caches must still be
        // written back (vflush drains both).
        for (v, t, d) in vcache.drain(..) {
            if d {
                e.push_str(&format!("var_{}={};", v, t));
            }
        }
    } else {
        vflush(&mut e, &mut vstack, &mut vcache);
    }
    o.push_str(&e);
}

/// A label's instruction index (`gen` has already rejected undefined labels).
fn resolve_in(p: &Program, name: &str) -> usize {
    *p.labels.get(name).unwrap_or_else(|| user_err!("gen", None, "undefined label {}", name))
}

/// Values with no computation: integer, float, and string literals, and a fn reference (a label's code address).
fn emit_literal(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
) {
    let p = em.p;
    let targets = em.targets;
    let start = s.start;
    let end = s.end;
    let prefix = s.prefix;
    let resolve = |name: &str| -> usize { resolve_in(p, name) };
    match ins {
        Ins::PushI(v) => {
            // Push literal directly: no C temp. This lets cc see constants
            // and strength-reduce (e.g. (x / 2LL) -> (x >> 1)).
            vstack.push(VEntry { expr: format!("{}LL", v), ty: VType::Int });
        }
        Ins::PushF(v) => {
            vstack.push(VEntry { expr: format!("{:?}", v), ty: VType::Float });
        }
        Ins::PushS(idx) => {
            vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, &format!("uf_mkp((void*)&uf_sl{})", idx));
        }
        Ins::PushAddr(l) => {
            // Peephole (with the Ins::If arm): `'exit if` where `exit` is
            // a trivial loop exit emits no address push — the If compiles
            // to a direct conditional break/cont.
            if matches!(p.op(i + 1), Some(Ins::If))
                && trivial_loop_exit(p, l)
                && !targets.contains(&i)
            {
                return;
            }
            // v12: flush (do not discard) so values like the if-condition
            // that precede the address are materialized on the real stack.
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            // The target may live outside an inlined body range (e.g. a
            // nested FOR body); only in-range targets get the prefix.
            let t = resolve(l);
            let lab = if t >= start && t < end && !prefix.is_empty() {
                plab(prefix, t)
            } else {
                plab("", t)
            };
            // v16: a label reference is a fn cell — the declared arity
            // and name ride the interned record for dynamic checks
            let ar = p.param_count(t);
            e.push_str(&format!("pushfn(cx,(void*)&&{},{},\"{}\");\n", lab, ar, l))
        }
        _ => unreachable!("not handled by emit_literal"),
    }
}

/// The runtime ops (`Ins::Simple`): most lower to one helper call; the ones with a compile-time fast path or an inline protocol are matched by helper name.
fn emit_simple(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
) {
    let p = em.p;
    let inline_ffolds = em.inline_ffolds;
    let shared_types = em.shared_types;
    let start = s.start;
    let end = s.end;
    let prefix = s.prefix;
    let depth = s.depth;
    let arr_ptr = s.arr_ptr;
    match ins {
        Ins::Simple(h) => {
            let bin = match *h {
                "op_add" => Some("uf_cadd"),
                "op_sub" => Some("uf_csub"),
                "op_mul" => Some("uf_cmul"),
                "op_and" => Some("uf_cand"),
                "op_div" => Some("uf_cdiv"),
                "op_rem" => Some("uf_crem"),
                "op_lt"  => Some("uf_clt"),
                "op_gt"  => Some("uf_cgt"),
                "op_lte" => Some("uf_clte"),
                "op_gte" => Some("uf_cgte"),
                "op_eq"  => Some("uf_ceq"),
                "op_or"  => Some("uf_cor"),
                "op_xor" => Some("uf_cxor"),
                "op_shr" => Some("uf_cshr"),
                _ => None,
            };
            let un = match *h {
                "op_inc" => Some("uf_cinc"),
                "op_dec" => Some("uf_cdec"),
                "op_not" => Some("uf_cnot"),
                _ => None,
            };
            if let Some(f) = bin {
                let b = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                let a = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                let rt = result_type(a.ty, b.ty);
                let is_arith = matches!(*h, "op_add"|"op_sub"|"op_mul"|"op_div"|"op_rem");
                let is_cmp = matches!(*h, "op_lt"|"op_gt"|"op_lte"|"op_gte"|"op_eq");
                // v13.1: raw-double fusion requires BOTH operand types known.
                // An Unknown operand may be an array/matrix handle whose
                // polymorphic dispatch lives in the uf_c* helpers.
                if (is_arith || is_cmp)
                    && (a.ty == VType::Float || b.ty == VType::Float)
                    && a.ty != VType::Unknown && b.ty != VType::Unknown
                    && a.ty != VType::FloatArr && b.ty != VType::FloatArr
                    && a.ty != VType::IntArr && b.ty != VType::IntArr
                {
                    // Float-dominant: a known float operand forces float
                    // semantics at runtime, so emit raw double arithmetic
                    // and convert the other operand inline (no Cell helper).
                    let fa = f64_expr(&a);
                    let fb = f64_expr(&b);
                    match *h {
                        "op_add" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("({} + {})", fa, fb), VType::Float, &fa, &fb); }
                        "op_sub" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("({} - {})", fa, fb), VType::Float, &fa, &fb); }
                        "op_mul" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("({} * {})", fa, fb), VType::Float, &fa, &fb); }
                        "op_div" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("({} / {})", fa, fb), VType::Float, &fa, &fb); }
                        "op_rem" => { vpush(&mut *e, &mut *vstack, &mut *vtmp, &format!("fmod({}, {})", fa, fb), VType::Float); }
                        "op_lt"  => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("(({} < {}) ? 1 : 0)", fa, fb), VType::Int, &fa, &fb); }
                        "op_gt"  => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("(({} > {}) ? 1 : 0)", fa, fb), VType::Int, &fa, &fb); }
                        "op_lte" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("(({} <= {}) ? 1 : 0)", fa, fb), VType::Int, &fa, &fb); }
                        "op_gte" => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("(({} >= {}) ? 1 : 0)", fa, fb), VType::Int, &fa, &fb); }
                        "op_eq"  => { vpush_cond(&mut *e, &mut *vstack, &mut *vtmp, format!("(({} == {}) ? 1 : 0)", fa, fb), VType::Int, &fa, &fb); }
                        _ => unreachable!(),
                    }
                } else if rt != VType::Unknown && a.ty != VType::Unknown && b.ty != VType::Unknown
                    && a.ty != VType::FloatArr && b.ty != VType::FloatArr
                    && a.ty != VType::IntArr && b.ty != VType::IntArr
                    && (!matches!(*h, "op_and"|"op_or"|"op_xor") || rt == VType::Int) {
                    // Peephole: Int division/modulo by a constant power-of-2
                    // literal. GCC can't strength-reduce idivq→shift inside
                    // our monolithic function, so we do it ourselves. C `/`
                    // truncates toward zero, while a signed right shift rounds
                    // negative values down. Keep the fast path for a provably
                    // non-negative literal; otherwise select the operation at
                    // runtime so negative dividends retain C semantics.
                    if rt == VType::Int && matches!(*h, "op_div"|"op_rem") {
                        if let Some(shift) = parse_const_pow2(&b.expr) {
                            let dividend = a.expr.clone();
                            let nonnegative_literal = dividend.trim_end_matches("LL")
                                .parse::<i64>().map_or(false, |n| n >= 0);
                            let divisor = 1i64 << shift;
                            let (div_expr, rem_expr) = if nonnegative_literal {
                                (format!("({} >> {})", dividend, shift),
                                 format!("({} & {})", dividend, divisor - 1))
                            } else {
                                (format!("(({} >= 0) ? ({} >> {}) : ({} / {}))",
                                    dividend, dividend, shift, dividend, divisor),
                                 format!("(({} >= 0) ? ({} & {}) : ({} % {}))",
                                    dividend, dividend, divisor - 1, dividend, divisor))
                            };
                            let expr = if *h == "op_div" { div_expr } else { rem_expr };
                            vpush_cond(&mut *e, &mut *vstack, &mut *vtmp,
                                expr, VType::Int, &a.expr, &b.expr);
                            return;
                        }
                    }
                    // Integer division / remainder must call runtime helpers
                    // so that division-by-zero is caught (try/retry) rather
                    // than constant-folded by the C compiler into SIGFPE.
                    if rt == VType::Int && matches!(*h, "op_div"|"op_rem") {
                        vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("{}({},{})", f, cell_of(&a), cell_of(&b)));
                        return;
                    }
                    let op_str = match *h {
                        "op_add" => Some("+"), "op_sub" => Some("-"),
                        "op_mul" => Some("*"),
                        "op_and" => Some("&"), "op_or" => Some("|"),
                        "op_xor" => Some("^"),
                        _ => None,
                    };
                    let cmp_str = match *h {
                        "op_lt" => Some("<"), "op_gt" => Some(">"),
                        "op_lte" => Some("<="), "op_gte" => Some(">="),
                        "op_eq" => Some("=="),
                        _ => None,
                    };
                    if *h == "op_shr" {
                        // SPEC: `a b shr` = logical a>>b (binary). A raw
                        // C `>>` is only folded when the amount is a
                        // literal in [0,64): shift counts >= the width are
                        // UB in C. Everything else takes the runtime
                        // helper, which dies on non-ints / out-of-range.
                        match b.expr.trim_end_matches("LL").parse::<i64>() {
                            Ok(n) if rt == VType::Int && n >= 0 && n < 64 => {
                                vpush_cond(&mut *e, &mut *vstack, &mut *vtmp,
                                    format!("({} >> {})", a.expr, b.expr), VType::Int, &a.expr, &b.expr)
                            }
                            _ => { vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                                &format!("{}({},{})", f, cell_of(&a), cell_of(&b))); }
                        }
                    } else if let Some(op) = op_str {
                        vpush_cond(&mut *e, &mut *vstack, &mut *vtmp,
                            format!("({} {} {})", a.expr, op, b.expr), rt, &a.expr, &b.expr);
                    } else if let Some(op) = cmp_str {
                        vpush_cond(&mut *e, &mut *vstack, &mut *vtmp,
                            format!("(({} {} {}) ? 1 : 0)", a.expr, op, b.expr), VType::Int, &a.expr, &b.expr);
                    } else {
                        // rem: use fmod for float, % for int
                        if rt == VType::Float {
                            vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                &format!("fmod({}, {})", a.expr, b.expr), VType::Float);
                        } else {
                            vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                &format!("({} % {})", a.expr, b.expr), VType::Int);
                        }
                    }
                } else {
                    // Fallback: unknown types, use Cell helpers. These are
                    // the polymorphic paths (array/matrix dispatch inside
                    // uf_cadd/csub/mul/div) and can allocate. Pending vstack
                    // temps live only in C variables of nk_run, invisible
                    // to the GC — materialize POINTER-BEARING entries onto
                    // the rooted ds first or a collection inside the helper
                    // can sweep them (v13.2). Scalar-only pending temps
                    // cannot be collected: skip the flush (hot loops run
                    // this path every iteration).
                    if vstack.iter().any(|t| matches!(t.ty, VType::Unknown | VType::FloatArr | VType::IntArr)) {
                        vflush(&mut *e, &mut *vstack, &mut *vcache);
                    }
                    vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                        &format!("{}({},{})", f, cell_of(&a), cell_of(&b)));
                }
            } else if let Some(f) = un {
                let a = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                if a.ty == VType::Float {
                    let op_str = match *h {
                        "op_inc" => Some("+1.0"),
                        "op_dec" => Some("-1.0"),
                        _ => None,
                    };
                    if let Some(op) = op_str {
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("({} {})", a.expr, op), VType::Float);
                    } else {
                        // Wrap back to Cell for unsupported float ops
                        vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("{}(uf_mkf({}))", f, a.expr));
                    }
                } else if a.ty == VType::Int {
                    let op_str = match *h {
                        "op_inc" => Some("+1"),
                        "op_dec" => Some("-1"),
                        _ => None,
                    };
                    if let Some(op) = op_str {
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("({} {})", a.expr, op), VType::Int);
                    } else if *h == "op_not" {
                        // !int → (int == 0) ? 1 : 0
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("(({} == 0) ? 1 : 0)", a.expr), VType::Int);
                    } else {
                        // Wrap back to Cell for unsupported int ops
                        vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("{}(uf_mki({}))", f, a.expr));
                    }
                } else {
                    vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, &format!("{}({})", f, cell_of(&a)));
                }
            } else {
                match *h {
                    "op_idx" => {
                        let ix = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let hh = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let ix_c = match ix.ty {
                            VType::Unknown => format!("({}).i", ix.expr),
                            _ => ix.expr.clone(),
                        };
                        vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, &format!("uf_cidx({},{})", cell_of(&hh), ix_c));
                    }
                    "op_seti" => {
                        let v = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let ix = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let hh = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let ix_c = match ix.ty {
                            VType::Unknown => format!("({}).i", ix.expr),
                            _ => ix.expr.clone(),
                        };
                        e.push_str(&format!("uf_cseti({},{},{});", cell_of(&hh), ix_c, cell_of(&v)));
                    }
                    "op_vget" | "op_get" => {
                        let idx = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let hh = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx_c = match idx.ty {
                            VType::Unknown => format!("({}).i", idx.expr),
                            _ => idx.expr.clone(),
                        };
                        if hh.ty == VType::FloatArr {
                            // Float-typed array: raw double load, no Cell
                            if let Some(p) = arr_ptr.get(&hh.expr) {
                                // Loop-hoisted element pointer
                                vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                    &format!("({})[{}]", p, idx_c), VType::Float);
                            } else {
                                vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                    &format!("((double*)uf_data((Hdr*)({}).i))[{}]", hh.expr, idx_c), VType::Float);
                            }
                        } else if hh.ty == VType::IntArr {
                            if let Some(p) = arr_ptr.get(&hh.expr) {
                                vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                    &format!("({})[{}]", p, idx_c), VType::Int);
                            } else {
                                vpush(&mut *e, &mut *vstack, &mut *vtmp,
                                    &format!("((int64_t*)uf_data((Hdr*)({}).i))[{}]", hh.expr, idx_c), VType::Int);
                            }
                        } else if *h == "op_vget" {
                            vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, &format!("uf_cvget({},{})", cell_of(&hh), idx_c));
                        } else {
                            vflush(&mut *e, &mut *vstack, &mut *vcache);
                            e.push_str(&format!("pushc(cx,{});pushc(cx,{});uf_cur_op=\"op_get\";op_get(cx);\n", cell_of(&hh), cell_of(&idx)));
                            vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, "pop(cx)");
                        }
                    }
                    "op_vset" | "op_set" => {
                        let v = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let hh = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx_c = match idx.ty {
                            VType::Unknown => format!("({}).i", idx.expr),
                            _ => idx.expr.clone(),
                        };
                        if hh.ty == VType::FloatArr {
                            // Float-typed array: raw double store, no Cell
                            if let Some(p) = arr_ptr.get(&hh.expr) {
                                e.push_str(&format!("({})[{}]={};", p, idx_c, f64_expr(&v)));
                            } else {
                                e.push_str(&format!("((double*)uf_data((Hdr*)({}).i))[{}]={};", hh.expr, idx_c, f64_expr(&v)));
                            }
                        } else if hh.ty == VType::IntArr {
                            let rhs = if v.ty == VType::Int { v.expr.clone() } else { format!("uf_i({})", cell_of(&v)) };
                            if let Some(p) = arr_ptr.get(&hh.expr) {
                                e.push_str(&format!("({})[{}]={};", p, idx_c, rhs));
                            } else {
                                e.push_str(&format!("((int64_t*)uf_data((Hdr*)({}).i))[{}]={};", hh.expr, idx_c, rhs));
                            }
                        } else if *h == "op_vset" {
                            e.push_str(&format!("uf_cvset({},{},{});", cell_of(&hh), idx_c, cell_of(&v)));
                        } else {
                            vflush(&mut *e, &mut *vstack, &mut *vcache);
                            e.push_str(&format!("pushc(cx,{});pushc(cx,{});pushc(cx,{});uf_cur_op=\"op_set\";op_set(cx);\n", cell_of(&hh), cell_of(&idx), cell_of(&v)));
                        }
                    }
                    "op_fbyte" => {
                        let off = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx_c = if idx.ty == VType::Int { idx.expr.clone() } else { format!("uf_i({})", cell_of(&idx)) };
                        let off_c = if off.ty == VType::Int { off.expr.clone() } else { format!("uf_i({})", cell_of(&off)) };
                        let fb = format!("_fb{}", *vtmp);
                        let fl = format!("_fl{}", *vtmp);
                        *vtmp += 1;
                        e.push_str(&format!(
                            "if(({})<0||({})>=uf_fsplit_nfields)die(\"FBYTE: index out of bounds\");int64_t {}=uf_fsplit_offsets[({})*2],{}=uf_fsplit_offsets[({})*2+1];if(({})<0||({})>={})die(\"FBYTE: out of bounds\");",
                            idx_c, idx_c, fb, idx_c, fl, idx_c, off_c, off_c, fl
                        ));
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("(int64_t)(uint8_t)uf_fsplit_line[{}+({})]", fb, off_c), VType::Int);
                    }
                    "op_fatoi" => {
                        let idx = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx_c = if idx.ty == VType::Int { idx.expr.clone() } else { format!("uf_i({})", cell_of(&idx)) };
                        e.push_str(&format!("if(({})<0||({})>=uf_fsplit_nfields)die(\"FATOI: index out of bounds\");", idx_c, idx_c));
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("(int64_t)strtoll(uf_fsplit_line+uf_fsplit_offsets[({})*2],0,10)", idx_c), VType::Int);
                    }
                    "op_fatof" => {
                        let idx = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let idx_c = if idx.ty == VType::Int { idx.expr.clone() } else { format!("uf_i({})", cell_of(&idx)) };
                        e.push_str(&format!("if(({})<0||({})>=uf_fsplit_nfields)die(\"FATOF: index out of bounds\");", idx_c, idx_c));
                        vpush(&mut *e, &mut *vstack, &mut *vtmp,
                            &format!("strtod(uf_fsplit_line+uf_fsplit_offsets[({})*2],0)", idx_c), VType::Float);
                    }
                    _ => {
                        let is_inlined_ffold = (*h == "op_ffold" || *h == "op_fsplit" || *h == "op_rangefold") && depth < 8 && inline_ffolds.contains_key(&i);
                        if is_inlined_ffold {
                            if let Some((bs, be)) = inline_ffolds.get(&i).copied() {
                                vflush(&mut *e, &mut *vstack, &mut *vcache);
                                if *h == "op_ffold" {
                                    /* inlined FFOLD: getline loop + line string + callback */
                                    e.push_str("{Cell _ff_acc=pop(cx),_ff_p=pop(cx);uf_fs_gate(uf_sptr(_ff_p),0);FILE*_fp=fopen(uf_sptr(_ff_p),\"r\");if(!_fp)die(\"FFOLD: cannot open file\");char*_line=0;size_t _ncap=0;ssize_t m;long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_FF_C_");
                                    e.push_str(&format!("{}{};cx->loops[fr].end=&&K_FF_E_{}{};long _ff_base=cx->sp;while((m=getline(&_line,&_ncap,_fp))>=0){{while(m>0&&(_line[m-1]=='\\n'||_line[m-1]=='\\r'))_line[--m]=0;Cell _ls=uf_str_new(_line,(size_t)m);pushc(cx,_ff_acc);pushc(cx,_ls);\n", prefix, i, prefix, i));
                                    let inner = format!("{}FF{}_", prefix, i);
                                    emit_range(&mut *e, em, &Scope { start: bs, end: be, prefix: &inner, depth: depth + 1, reg: &HashMap::new(), arr_ptr: &HashMap::new(), shared_hoist: &HashMap::new(), suppress_flush: false });
                                    e.push_str(&format!("K_FF_C_{}{}:;_ff_acc=pop(cx);cx->sp=_ff_base+1;}}K_FF_E_{}{}:;cx->lsp=fr;free(_line);fclose(_fp);pushc(cx,_ff_acc);}}\n", prefix, i, prefix, i));
                                } else if *h == "op_fsplit" {
                                    /* inlined FSPLIT: getline loop + in-place split + field offsets + callback */
                                    /* mmap sized regular files (bench CSVs/logs); pipes/stdin
                                           and other un-statable paths fall back to getline. */
                                    e.push_str("{Cell _ff_acc=pop(cx),_ff_sep=pop(cx),_ff_p=pop(cx);const char*_E=uf_sptr(_ff_sep);if(!*_E)die(\"FSPLIT: empty separator\");size_t _el=strlen(_E);uf_fs_gate(uf_sptr(_ff_p),0);int _fd=open(uf_sptr(_ff_p),O_RDONLY);if(_fd<0)die(\"FSPLIT: cannot open file\");struct stat _st;if(fstat(_fd,&_st))die(\"FSPLIT: fstat\");int _mmap=S_ISREG(_st.st_mode)&&_st.st_size>0;char*_map=(char*)MAP_FAILED;char*_mp=0;char*_mend=0;FILE*_fp=0;if(_mmap){_map=(char*)mmap(0,(size_t)_st.st_size,PROT_READ,MAP_PRIVATE,_fd,0);if(_map==(char*)MAP_FAILED)_mmap=0;else{_mp=_map;_mend=_map+(size_t)_st.st_size;}}if(!_mmap){_fp=fdopen(_fd,\"r\");if(!_fp)die(\"FSPLIT: cannot open file\");_fd=-1;}char*_line=0;size_t _ncap=0;\n");
                                    let mut ff_arr: HashMap<String, String> = HashMap::new();
                                    let mut ff_sh: HashMap<String, (String, VType)> = HashMap::new();
                                    let mut ff_mut: Vec<(String, String, VType)> = Vec::new();
                                    if !tu_has_threads(p) {
                                        let reach = reachable_from(p, bs..be);
                                        if !reachable_has_opaque_write(p, &reach) {
                                            let names = shared_readonly_in(p, reach.iter().copied());
                                            emit_shared_hoists(&mut *e, &names, shared_types, &mut ff_sh, &mut ff_arr, &format!("{}FF{}", prefix, i));
                                            let mu = shared_written_scalars_in(p, reach.into_iter(), shared_types);
                                            emit_shared_mut_hoists(&mut *e, &mu, shared_types, &mut ff_sh, &mut ff_mut, &format!("{}FF{}", prefix, i));
                                        }
                                    }
                                    e.push_str("long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_FF_C_");
                                    e.push_str(&format!("{}{};cx->loops[fr].end=&&K_FF_E_{}{};long _ff_base=cx->sp;for(;;){{size_t m=0;if(_mmap){{if(_mp>=_mend)break;char*_nl=(char*)memchr(_mp,'\\n',(size_t)(_mend-_mp));m=(size_t)((_nl?_nl:_mend)-_mp);if(m+1>_ncap){{_ncap=m+1;_line=(char*)realloc(_line,_ncap);if(!_line)die(\"out of memory\");}}memcpy(_line,_mp,m);_line[m]=0;if(_nl)_mp=_nl+1;else _mp=_mend;}}else{{ssize_t _gl=getline(&_line,&_ncap,_fp);if(_gl<0)break;m=(size_t)_gl;}}\n", prefix, i, prefix, i));
                                    /* set up fsplit thread-locals for fget/fatoi/fsget/fbyte */
                                    e.push_str("while(m>0&&(_line[m-1]=='\\n'||_line[m-1]=='\\r'))_line[--m]=0;\n");
                                    e.push_str("uf_fsplit_line=_line;uf_fsplit_parent=(Hdr*)_line;\n");
                                    e.push_str("uf_fsplit_nfields=0;char*_cur=_line;\n");
                                    e.push_str("while(uf_fsplit_nfields<128){size_t _rem=m-(size_t)(_cur-_line);char*_sp=_el==1?(char*)memchr(_cur,_E[0],_rem):strstr(_cur,_E);if(!_sp){uf_fsplit_offsets[uf_fsplit_nfields*2]=(int64_t)(_cur-_line);uf_fsplit_offsets[uf_fsplit_nfields*2+1]=(int64_t)_rem;uf_fsplit_nfields++;break;}*_sp=0;uf_fsplit_offsets[uf_fsplit_nfields*2]=(int64_t)(_cur-_line);uf_fsplit_offsets[uf_fsplit_nfields*2+1]=(int64_t)(_sp-_cur);uf_fsplit_nfields++;_cur=_sp+_el;}\n");
                                    e.push_str("pushc(cx,_ff_acc);pushi(cx,uf_fsplit_nfields);\n");
                                    let inner = format!("{}FF{}_", prefix, i);
                                    emit_range(&mut *e, em, &Scope { start: bs, end: be, prefix: &inner, depth: depth + 1, reg: &HashMap::new(), arr_ptr: &ff_arr, shared_hoist: &ff_sh, suppress_flush: false });
                                    e.push_str(&format!("K_FF_C_{}{}:;_ff_acc=pop(cx);cx->sp=_ff_base+1;}}K_FF_E_{}{}:;", prefix, i, prefix, i));
                                    emit_shared_mut_writeback(&mut *e, &ff_mut);
                                    e.push_str("cx->lsp=fr;free(_line);if(_map!=(char*)MAP_FAILED)munmap(_map,(size_t)_st.st_size);if(_fp)fclose(_fp);else if(_fd>=0)close(_fd);uf_fsplit_line=0;pushc(cx,_ff_acc);}\n");
                                } else if *h == "op_rangefold" {
                                    /* inlined RANGEFOLD: count loop + callback */
                                    e.push_str(&format!("{{Cell _rf_acc=pop(cx);int64_t _rf_cnt=uf_i(pop(cx));long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_RF_C_{}{};cx->loops[fr].end=&&K_RF_E_{}{};long _rf_base=cx->sp;for(int64_t _rf_k=0;_rf_k<_rf_cnt;_rf_k++){{pushc(cx,_rf_acc);pushi(cx,_rf_k);\n", prefix, i, prefix, i));
                                    let inner = format!("{}RF{}_", prefix, i);
                                    emit_range(&mut *e, em, &Scope { start: bs, end: be, prefix: &inner, depth: depth + 1, reg: &HashMap::new(), arr_ptr: &HashMap::new(), shared_hoist: &HashMap::new(), suppress_flush: false });
                                    e.push_str(&format!("K_RF_C_{}{}:;_rf_acc=pop(cx);cx->sp=_rf_base+1;}}K_RF_E_{}{}:;cx->lsp=fr;pushc(cx,_rf_acc);}}\n", prefix, i, prefix, i));
                                }
                            }
                        } else {
                            if *h == "op_drop" {
                                if let Some(off) = p.ins[i].param_guard {
                                    // v13.1: `_!` parameter — pop the cell or
                                    // die (null-fill removed)
                                    let base = param_base(prefix);
                                    let diee = sb_die_expr(p, i);
                                    e.push_str(&format!("if(cx->sp>{}&&cx->sp>0){{pop(cx);}}else{{{};}}\n", base_off(base, off), diee));
                                    return;
                                }
                            }
                            vflush(&mut *e, &mut *vstack, &mut *vcache);
                            // Suppressed callback PushAddr (inlining
                            // analysis): the generic op pops it.
                            if depth >= 8 && inline_ffolds.contains_key(&i) {
                                if let Some((bs, _)) = inline_ffolds.get(&i).copied() {
                                    e.push_str(&format!("pushfn(cx,(void*)&&{},{},\"{}\");", addr_lab(start, end, prefix, bs), fn_meta(p, bs).0, fn_meta(p, bs).1));
                                }
                            }
                            let gate = crate::ext::runtime_gate(h);
                            if !gate.is_empty() {
                                e.push_str(&gate);
                            }
                            e.push_str(&format!("uf_cur_op=\"{}\";{}(cx);\n", h, h));
                        }
                    }
                }
            }
        }
        _ => unreachable!("not handled by emit_simple"),
    }
}

/// `for` and `while`, inlined as C loops when their bodies allow (a renamed copy of the body, recursively emitted) and as subroutine calls otherwise; `break`/`continue`.
fn emit_loops(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
) {
    let p = em.p;
    let inline_fors = em.inline_fors;
    let inline_whiles = em.inline_whiles;
    let inline_ifs = em.inline_ifs;
    let numeric = em.numeric;
    let shared_types = em.shared_types;
    let local_types = em.local_types;
    let debug = em.opts.debug;
    let start = s.start;
    let end = s.end;
    let prefix = s.prefix;
    let depth = s.depth;
    let reg = s.reg;
    let arr_ptr = s.arr_ptr;
    let shared_hoist = s.shared_hoist;
    let resolve = |name: &str| -> usize { resolve_in(p, name) };
    match ins {
        Ins::For => {
            // v12: flush virtual stack so the count/address pushed by
            // PushAddr are on the real stack, then pop from there.
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            let inl = if depth < 8 {
                inline_fors.get(&i).copied()
            } else {
                None
            };
            match inl {
                Some((bs, be)) => {
                    // Compile-time-known body: direct C loop over a
                    // renamed inline copy; no call-stack or indirect
                    // jumps per iteration. The iteration index is pushed
                    // on the real ds per iteration, exactly as the
                    // subroutine path does. A dynamic loop frame lets
                    // BREAK/CONT unwind out of the C loop.
                    //
                    // Register-cache typed locals across the loop (same
                    // scheme as inlined WHILE): safe when the body makes
                    // no calls and takes no indirect jumps except IFs
                    // whose continuation is a trivial loop exit
                    // (break/cont then ret) that never touches locals.
                    // Inherit parent's register cache so nested for loops
                    // share the same C locals without cx->locals[] round-trips.
                    let inherited: std::collections::HashSet<usize> = reg.keys().copied().collect();
                    let inherited_arr: HashMap<String, String> = arr_ptr.clone();
                    let inherited_sh: HashMap<String, (String, VType)> = shared_hoist.clone();
                    let mut reg: HashMap<usize, (String, VType)> = reg.clone();
                    // v16.1: the element-vs-index kind is not static, so
                    // the body's index-bind slot may receive non-int
                    // elements — its Int/numeric promotion (inferred
                    // from index pushes) is only sound when the count is
                    // a compile-time literal. The slot must be dropped
                    // after the scan too: it re-enters reg through any
                    // later use of the same slot in the body.
                    let literal_count = i >= start + 2
                        && matches!(
                            p.ins[i - 2].op,
                            Ins::PushI(_) | Ins::PushF(_)
                        );
                    let bind_id = match &p.ins[bs].op {
                        Ins::LocalSetI(id) => Some(*id),
                        _ => None,
                    };
                    {
                        let escapable = debug
                            || range_has_escaping_ctl(p, bs..be, inline_whiles, inline_fors, inline_ifs);
                        if !escapable {
                            for k in bs..be {
                                let id = match &p.ins[k].op {
                                    Ins::LocalGetI(id) | Ins::LocalSetI(id) => *id,
                                    _ => continue,
                                };
                                if reg.contains_key(&id) { continue; }
                                let key = p.ins[k].body * 1000000 + id;
                                let ty = local_types.get(&key).copied().unwrap_or(VType::Unknown);
                                if ty == VType::Int || ty == VType::Float {
                                    reg.insert(id, (format!("_r{}", id), ty));
                                } else if numeric.contains(&key) {
                                    // Proven numeric-only slot: cache as a
                                    // plain Cell C local (no pointers, so
                                    // GC-safe), skipping the locals memory
                                    reg.insert(id, (format!("_r{}", id), VType::Unknown));
                                }
                            }
                        }
                    }
                    if let (Some(bid), false) = (bind_id, literal_count) {
                        if !inherited.contains(&bid) {
                            reg.remove(&bid);
                        }
                    }
                    let mut regs: Vec<_> = reg.iter().collect();
                    regs.sort_by_key(|(id, _)| *id);
                    // Hoist array element pointers (FloatArr and IntArr)
                    // and read-only shared-var snapshots. Inherit parent
                    // hoists so nested loops reuse the same C locals.
                    let mut arr_ptr: HashMap<String, String> = inherited_arr.clone();
                    let mut shared_hoist: HashMap<String, (String, VType)> = inherited_sh.clone();
                    let escapable2 = debug
                        || range_has_escaping_ctl(p, bs..be, inline_whiles, inline_fors, inline_ifs);
                    if !escapable2 {
                        hoist_local_arr_ptrs(p, bs..be, local_types, &mut arr_ptr);
                    }
                    let mut owned_mut: Vec<(String, String, VType)> = Vec::new();
                    let (sh_names, sh_muts) = if !tu_has_threads(p) {
                        let reach = reachable_from(p, bs..be);
                        if reachable_has_opaque_write(p, &reach) {
                            (Vec::new(), Vec::new())
                        } else {
                            let ro = shared_readonly_in(p, reach.iter().copied());
                            let mu = shared_written_scalars_in(p, reach.into_iter(), shared_types);
                            (ro, mu)
                        }
                    } else { (Vec::new(), Vec::new()) };
                    e.push_str(&format!("{{long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_FC_{}{};cx->loops[fr].end=&&K_FE_{}{};long _sp0=cx->sp;\n", prefix, i, prefix, i));
                    // Only declare registers new to this loop scope;
                    // inherited ones are already in C locals from the parent.
                    for (id, (name, ty)) in &regs {
                        if inherited.contains(id) { continue; }
                        match ty {
                            VType::Int => e.push_str(&format!("int64_t {}=uf_i(cx->locals[cx->local_base+{}]);\n", name, id)),
                            VType::Float => e.push_str(&format!("double {}=uf_f(cx->locals[cx->local_base+{}]);\n", name, id)),
                            _ => e.push_str(&format!("Cell {}=cx->locals[cx->local_base+{}];\n", name, id)),
                        }
                    }
                    {
                        let mut arrps: Vec<_> = arr_ptr.iter().collect();
                        arrps.sort();
                        for (expr, name) in &arrps {
                            if inherited_arr.contains_key(*expr) { continue; }
                            e.push_str(&arr_ptr_cdecl(name, expr));
                        }
                    }
                    emit_shared_hoists(&mut *e, &sh_names, shared_types, &mut shared_hoist, &mut arr_ptr, &format!("{}{}", prefix, i));
                    emit_shared_mut_hoists(&mut *e, &sh_muts, shared_types, &mut shared_hoist, &mut owned_mut, &format!("{}{}", prefix, i));
                    // v16.1: count-or-collection — a list/array/tensor
                    // iterates its ELEMENTS (length captured at entry),
                    // anything count-shaped (int, numeric string, float)
                    // is a count loop pushing the index.
                    e.push_str("{Cell _fc=pop(cx);Hdr* _fh=0;int64_t cnt=uf_for_bounds(_fc,&_fh);/* the collection lives only in this C local across the body — a GC inside the body (file_fold_lines over a big file) must not sweep it */UF_PROTECT((void**)(void*)&_fc.i);");
                    // If the body immediately stores the index into a
                    // register-cached Int local, assign uf_k directly
                    // and skip the push/pop/store.
                    let reg_store = if literal_count {
                        if let Ins::LocalSetI(id) = &p.ins[bs].op {
                            if let Some((name, VType::Int)) = reg.get(id) {
                                Some((name, *id))
                            } else { None }
                        } else { None }
                    } else { None };
                    if let Some((name, _)) = &reg_store {
                        e.push_str(&format!("for(int64_t uf_k=0;uf_k<cnt;uf_k++){{{}=(_fh?uf_i(uf_cidx(_fc,uf_k)):uf_k);\n", name));
                    } else {
                        e.push_str(&format!("for(int64_t uf_k=0;uf_k<cnt;uf_k++){{if(_fh)pushc(cx,uf_cidx(_fc,uf_k));else pushi(cx,uf_k);\n"));
                    }
                    let eff_bs = if reg_store.is_some() { bs + 1 } else { bs };
                    let inner = format!("{}F{}_", prefix, i);
                    emit_range(&mut *e, em, &Scope { start: eff_bs, end: be, prefix: &inner, depth: depth + 1, reg: &reg, arr_ptr: &arr_ptr, shared_hoist: &shared_hoist, suppress_flush: false });
                    e.push_str(&format!("K_FC_{}{}:;cx->sp=_sp0;}}\nK_FE_{}{}:;UF_UNPROTECT();", prefix, i, prefix, i));
                    for (id, (name, ty)) in &regs {
                        if inherited.contains(id) { continue; }
                        match ty {
                            VType::Int => e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mki({});", id, name)),
                            VType::Float => e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mkf({});", id, name)),
                            _ => e.push_str(&format!("cx->locals[cx->local_base+{}]={};", id, name)),
                        }
                    }
                    emit_shared_mut_writeback(&mut *e, &owned_mut);
                    e.push_str("cx->lsp=fr;}}\n");
                }
                None => {
                    // The suppressed PushAddr (inlining analysis) must be
                    // re-materialized: the generic path pops the body
                    // address from the stack.
                    if let Some((bs, _)) = inline_fors.get(&i).copied() {
                        e.push_str(&format!("pushfn(cx,(void*)&&{},{},\"{}\");", addr_lab(start, end, prefix, bs), fn_meta(p, bs).0, fn_meta(p, bs).1));
                    }
                    e.push_str(&format!(
                    "{{const void* t=uf_fn_addr(pop(cx));Cell _fc=pop(cx);Hdr* _fh=0;int64_t cnt=uf_for_bounds(_fc,&_fh);long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_FC_{}{};cx->loops[fr].end=&&K_FE_{}{};/* the collection lives only in this C local across the body — a GC inside the callback must not sweep it */UF_PROTECT((void**)(void*)&_fc.i);for(int64_t k=0;k<cnt;k++){{if(_fh)pushc(cx,uf_cidx(_fc,k));else pushi(cx,k);uf_cspush(cx,&&K_{}{},cx->sp-1);goto *t;K_{}{}:;if(cx->sp>0)pop(cx);K_FC_{}{}:;}}K_FE_{}{}:;UF_UNPROTECT();cx->lsp=fr;}}\n",
                    prefix, i, prefix, i, prefix, i, prefix, i, prefix, i, prefix, i
                    ));
                }
            }
        }
        Ins::While => {
            // Inlined while pops no code addresses; stray pass-through
            // values (c! / found! before the next while) must not hit the
            // data stack. The subroutine path still needs a real flush
            // so it can pop the cond/body addresses.
            let while_inlined = depth < 8 && inline_whiles.contains_key(&i);
            if while_inlined {
                vdiscard(&mut *e, &mut *vstack, &mut *vcache);
            } else {
                vflush(&mut *e, &mut *vstack, &mut *vcache);
                // Suppressed cond/body PushAddrs (inlining analysis) must
                // be re-materialized for the generic path (cond then
                // body, body on top).
                if depth >= 8 {
                    if let Some((bbs, _, cbs, _)) = inline_whiles.get(&i).copied() {
                        e.push_str(&format!(
                            "pushfn(cx,(void*)&&{},{},\"{}\");pushfn(cx,(void*)&&{},{},\"{}\");",
                            addr_lab(start, end, prefix, cbs), fn_meta(p, cbs).0, fn_meta(p, cbs).1,
                            addr_lab(start, end, prefix, bbs), fn_meta(p, bbs).0, fn_meta(p, bbs).1
                        ));
                    }
                }
            }
            // v13: cond/body declared arities set the per-call drain points
            let (cond_arity, body_arity) = if i >= 2 {
                match (&p.ins[i - 2].op, &p.ins[i - 1].op) {
                    (Ins::PushAddr(cl), Ins::PushAddr(bl)) => (
                        p.param_count(resolve(cl)),
                        p.param_count(resolve(bl)),
                    ),
                    _ => (0, 0),
                }
            } else { (0, 0) };
            if depth < 8 {
                if let Some((bbs, bbe, cbs, cbe)) = inline_whiles.get(&i).copied() {
                    let inner_c = format!("{}WC{}_", prefix, i);
                    let inner_b = format!("{}WB{}_", prefix, i);
                    // Trim the cond's trailing PushI (the `ret <lit>`
                    // value) only when the cond has no pass-through
                    // stores: with stores (v15: one stack effect per
                    // token) the trimmed ret value is what the pop path
                    // must test — the store pass-throughs must stay
                    // BELOW it, matching the generic call semantics
                    // (RET drains the frame, pushes only the value).
                    let cond_stores = (cbs..cbe).any(|k| matches!(
                        p.ins[k].op,
                        Ins::LocalSet(_) | Ins::SetV(_) | Ins::LocalSetI(_)
                    ));
                    let cbe_trim = if !cond_stores
                        && cbe > cbs + 1
                        && matches!(p.ins[cbe - 1].op, Ins::PushI(_))
                    {
                        cbe - 1
                    } else {
                        cbe
                    };
                    let bbe_trim = if bbe > bbs + 1 && matches!(p.ins[bbe - 1].op, Ins::PushI(_)) { bbe - 1 } else { bbe };
                    // Register-cache typed locals across the loop. Nested
                    // inlined while/for/if share this cache (inherited from
                    // the parent, same as FOR) so n-queens' column search
                    // keeps `c`/`found` in C locals instead of cx->locals[].
                    let inherited: std::collections::HashSet<usize> = reg.keys().copied().collect();
                    let mut reg: HashMap<usize, (String, VType)> = reg.clone();
                    {
                        let escapable = debug
                            || range_has_escaping_ctl(
                                p,
                                (cbs..cbe_trim).chain(bbs..bbe_trim),
                                inline_whiles, inline_fors, inline_ifs,
                            );
                        if std::env::var("NK_DEBUG_REG").is_ok() {
                            eprintln!("[reg] while@{} esc={} range={}..{}+{}..{}", i, escapable, cbs, cbe_trim, bbs, bbe_trim);
                        }
                        if !escapable {
                            for k in (cbs..cbe_trim).chain(bbs..bbe_trim) {
                                let id = match &p.ins[k].op {
                                    Ins::LocalGetI(id) | Ins::LocalSetI(id) => *id,
                                    _ => continue,
                                };
                                if reg.contains_key(&id) { continue; }
                                let key = p.ins[k].body * 1000000 + id;
                                let ty = local_types.get(&key).copied().unwrap_or(VType::Unknown);
                                if std::env::var("NK_DEBUG_REG").is_ok() {
                                    eprintln!("[reg]   id={} key={} ty={:?}", id, key, ty);
                                }
                                if ty == VType::Int || ty == VType::Float {
                                    reg.insert(id, (format!("_r{}", id), ty));
                                } else if numeric.contains(&key) {
                                    reg.insert(id, (format!("_r{}", id), VType::Unknown));
                                }
                            }
                        }
                    }
                    let mut regs: Vec<_> = reg.iter().collect();
                    regs.sort_by_key(|(id, _)| *id);
                    // Hoist IntArr/FloatArr element pointers and read-only
                    // shared-var snapshots (seqlock once at loop entry).
                    let inherited_arr: HashMap<String, String> = arr_ptr.clone();
                    let mut arr_ptr: HashMap<String, String> = inherited_arr.clone();
                    let mut shared_hoist: HashMap<String, (String, VType)> = shared_hoist.clone();
                    let escapable2 = debug
                        || range_has_escaping_ctl(
                            p,
                            (cbs..cbe_trim).chain(bbs..bbe_trim),
                            inline_whiles, inline_fors, inline_ifs,
                        );
                    if !escapable2 {
                        hoist_local_arr_ptrs(p, (cbs..cbe_trim).chain(bbs..bbe_trim), local_types, &mut arr_ptr);
                    }
                    let mut owned_mut: Vec<(String, String, VType)> = Vec::new();
                    let (sh_names, sh_muts) = if !tu_has_threads(p) {
                        let reach = reachable_from(p, (cbs..cbe_trim).chain(bbs..bbe_trim));
                        if reachable_has_opaque_write(p, &reach) {
                            (Vec::new(), Vec::new())
                        } else {
                            let ro = shared_readonly_in(p, reach.iter().copied());
                            let mu = shared_written_scalars_in(p, reach.into_iter(), shared_types);
                            (ro, mu)
                        }
                    } else { (Vec::new(), Vec::new()) };
                    e.push_str(&format!("{{long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;cx->loops[fr].cont=&&K_WC_{}{};cx->loops[fr].end=&&K_WE_{}{};long _sp0=cx->sp;\n", prefix, i, prefix, i));
                    for (id, (name, ty)) in &regs {
                        if inherited.contains(id) { continue; }
                        match ty {
                            VType::Int => e.push_str(&format!("int64_t {}=uf_i(cx->locals[cx->local_base+{}]);\n", name, id)),
                            VType::Float => e.push_str(&format!("double {}=uf_f(cx->locals[cx->local_base+{}]);\n", name, id)),
                            _ => e.push_str(&format!("Cell {}=cx->locals[cx->local_base+{}];\n", name, id)),
                        }
                    }
                    {
                        let mut arrps: Vec<_> = arr_ptr.iter().collect();
                        arrps.sort();
                        for (expr, name) in &arrps {
                            if inherited_arr.contains_key(*expr) { continue; }
                            e.push_str(&arr_ptr_cdecl(name, expr));
                        }
                    }
                    emit_shared_hoists(&mut *e, &sh_names, shared_types, &mut shared_hoist, &mut arr_ptr, &format!("{}{}", prefix, i));
                    emit_shared_mut_hoists(&mut *e, &sh_muts, shared_types, &mut shared_hoist, &mut owned_mut, &format!("{}{}", prefix, i));
                    e.push_str(&format!("K_WC_{}{}:;{{Cell _wc;{{\n", prefix, i));
                    // Emit the cond into a side buffer; if it ends with a
                    // plain typed value push, peel it into a direct C test
                    // and skip the data-stack round trip entirely.
                    let mut ce = String::new();
                    emit_range(&mut ce, em, &Scope { start: cbs, end: cbe_trim, prefix: &inner_c, depth: depth + 1, reg: &reg, arr_ptr: &arr_ptr, shared_hoist: &shared_hoist, suppress_flush: false });
                    let mut direct_cond: Option<String> = None;
                    // Peel only a clean single-push cond: with store
                    // pass-throughs in the cond body (one stack effect
                    // per token) the last pushi is a pass-through temp,
                    // not the cond's value — peeling it would test the
                    // wrong cell and leak the pushes (they never get
                    // popped). Fall through to the pop path, which the
                    // per-iteration sp reset cleans up.
                    let cond_pushes: usize = ["pushi(cx,", "pushf(cx,", "pushc(cx,", "pushfn(cx,", "pushp(cx,"]
                        .iter()
                        .map(|t| ce.matches(t).count())
                        .sum();
                    if ce.ends_with(");") && cond_pushes == 1 {
                        for tag in ["pushi(cx,", "pushf(cx,"] {
                            if let Some(pos) = ce.rfind(tag) {
                                let expr = &ce[pos + tag.len()..ce.len() - 2];
                                // single expression: balanced parens, no
                                // semicolons or string literals inside
                                let mut dp = 0i32;
                                let mut ok = !expr.contains('"') && !expr.contains(';');
                                if ok {
                                    for ch in expr.chars() {
                                        match ch { '(' => dp += 1, ')' => dp -= 1, _ => {} }
                                        if dp < 0 { ok = false; break; }
                                    }
                                }
                                if ok && dp == 0 {
                                    direct_cond = Some(expr.to_string());
                                    ce.truncate(pos);
                                    break;
                                }
                            }
                        }
                    }
                    e.push_str(&ce);
                    match direct_cond {
                        // keep the test inside the block where the cond
                        // temps are declared
                        Some(expr) => e.push_str(&format!("if(({})==0)goto K_WE_{}{};}};\n", expr, prefix, i)),
                        None => e.push_str(&format!("}}_wc=pop(cx);if(!uf_truthy(_wc))goto K_WE_{}{};\n", prefix, i)),
                    }
                    e.push_str("{\n");
                    // Dead-flush suppression: the loop's `cx->sp=_sp0`
                    // discards everything the body pushed, so in a
                    // register-cached (non-escapable) body the @flush and
                    // end-of-range pushes are pure overhead (each is a real
                    // pushc call + a memory round trip for the accumulator).
                    // Suppress them only when nothing can read the ds:
                    // no list/dict literals (they build from the ds) and the
                    // ret operand starts with a push (a leading bare pop
                    // would read the @flush strays).
                    let body_esc = debug
                        || range_has_escaping_ctl(
                            p, bbs..bbe_trim, inline_whiles, inline_fors, inline_ifs,
                        );
                    let last_flush = (bbs..bbe_trim).rev().find(|&k| matches!(p.ins[k].op, Ins::Flush));
                    let operand_push_first = match last_flush {
                        Some(f) => f + 1 >= bbe_trim || matches!(p.ins[f + 1].op,
                            Ins::PushI(_) | Ins::PushF(_) | Ins::PushS(_) |
                            Ins::LocalGetI(_) | Ins::PushAddr(_) | Ins::GetV(_)),
                        None => true,
                    };
                    let body_suppress = !body_esc && operand_push_first
                        && !(bbs..bbe_trim).any(|k| matches!(p.ins[k].op, Ins::ListLit | Ins::DictLit));
                    emit_range(&mut *e, em, &Scope { start: bbs, end: bbe_trim, prefix: &inner_b, depth: depth + 1, reg: &reg, arr_ptr: &arr_ptr, shared_hoist: &shared_hoist, suppress_flush: body_suppress });
                    // With dead-flush suppression active the body never
                    // touches the data stack (no pushes, and a `pop(cx)`
                    // would mean a vpop-empty the suppression guards
                    // against), so cx->sp stays == _sp0 for the whole loop
                    // and the per-iteration reset is a redundant memory
                    // store that also forces GCC to spill loop
                    // accumulators. Drop it; sp is already correct at exit.
                    let sp_stable = body_suppress && !e.contains("pop(cx)");
                    if sp_stable {
                        e.push_str(&format!("}}goto K_WC_{}{};}}\nK_WE_{}{}:;cx->sp=_sp0;", prefix, i, prefix, i));
                    } else {
                        e.push_str(&format!("}}cx->sp=_sp0;goto K_WC_{}{};}}\nK_WE_{}{}:;cx->sp=_sp0;", prefix, i, prefix, i));
                    }
                    for (id, (name, ty)) in &regs {
                        if inherited.contains(id) { continue; }
                        match ty {
                            VType::Int => e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mki({});", id, name)),
                            VType::Float => e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mkf({});", id, name)),
                            _ => e.push_str(&format!("cx->locals[cx->local_base+{}]={};", id, name)),
                        }
                    }
                    emit_shared_mut_writeback(&mut *e, &owned_mut);
                    e.push_str("cx->lsp=fr;}\n");
                    return;
                }
            }
            e.push_str(&format!(
                "{{const void* bod=uf_fn_addr(pop(cx));Cell cc=pop(cx);const void* cnd=(cc.tag==T_FN)?uf_fn_addr(cc):0;long fr=cx->lsp++;if(cx->lsp>=64)die(\"loops nested too deep\");cx->loops[fr].cspl=cx->csp;\n\
                     K_WT_{}{}:;cx->loops[fr].cont=&&K_WT_{}{};cx->loops[fr].end=&&K_WE_{}{};\n\
                     if(cnd){{uf_cspush(cx,&&K_WC_{}{},cx->sp>{}?cx->sp-{}:0);goto *cnd;K_WC_{}{}:;if(!uf_truthy(pop(cx)))goto K_WE_{}{};}}\n\
                     else if(!uf_truthy(cc))goto K_WE_{}{};\n\
                     uf_cspush(cx,&&K_WB_{}{},cx->sp>{}?cx->sp-{}:0);goto *bod;K_WB_{}{}:;pop(cx);\n\
                     goto K_WT_{}{};\n\
                     K_WE_{}{}:;cx->lsp=fr;}}\n",
                prefix, i, prefix, i, prefix, i,
                prefix, i, cond_arity, cond_arity, prefix, i, prefix, i,
                prefix, i,
                prefix, i, body_arity, body_arity, prefix, i,
                prefix, i,
                prefix, i
            ))
        }
        Ins::Break => {
            vdiscard(&mut *e, &mut *vstack, &mut *vcache);
            e.push_str("{if(cx->lsp<=0)die(\"break outside loop\");cx->lsp--;cx->csp=cx->loops[cx->lsp].cspl;goto *cx->loops[cx->lsp].end;}\n")
        }
        Ins::Cont => {
            vdiscard(&mut *e, &mut *vstack, &mut *vcache);
            e.push_str("{if(cx->lsp<=0)die(\"cont outside loop\");cx->csp=cx->loops[cx->lsp-1].cspl;goto *cx->loops[cx->lsp-1].cont;}\n")
        }
        _ => unreachable!("not handled by emit_loops"),
    }
}

/// `if` / `if_else`: an inlined C branch or a call to the chosen body.
fn emit_branch(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
) {
    let p = em.p;
    let targets = em.targets;
    let inline_ifs = em.inline_ifs;
    let start = s.start;
    let end = s.end;
    let prefix = s.prefix;
    let depth = s.depth;
    let reg = s.reg;
    let arr_ptr = s.arr_ptr;
    let shared_hoist = s.shared_hoist;
    let resolve = |name: &str| -> usize { resolve_in(p, name) };
    match ins {
        Ins::If => {
            // Peephole (with the Ins::PushAddr arm): `'exit if` where
            // `exit`'s body is only break/cont becomes a direct
            // conditional loop exit — the condition stays a C expression
            // (no ds round trip) and no continuation is pushed.
            if i > start {
                if let Ins::PushAddr(l) = &p.ins[i - 1].op {
                    // a fn cell immediately below the body addr is the
                    // COND (v16.1 polymorphic conds) — the peephole
                    // tests values only
                    let fn_cond = i > start + 1 && matches!(p.ins[i - 2].op, Ins::PushAddr(_));
                    if trivial_loop_exit(p, l) && !fn_cond && !targets.contains(&(i - 1)) {
                        let tb = resolve(l);
                        let is_break = matches!(p.ins[tb].op, Ins::Break);
                        let c = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let test = match c.ty {
                            VType::Int | VType::Float => format!("({})!=0", c.expr),
                            _ => format!("!uf_zero({})", c.expr),
                        };
                        if is_break {
                            e.push_str(&format!("if({}){{if(cx->lsp<=0)die(\"break outside loop\");cx->lsp--;cx->csp=cx->loops[cx->lsp].cspl;goto *cx->loops[cx->lsp].end;}}\n", test));
                        } else {
                            e.push_str(&format!("if({}){{if(cx->lsp<=0)die(\"cont outside loop\");cx->csp=cx->loops[cx->lsp-1].cspl;goto *cx->loops[cx->lsp-1].cont;}}\n", test));
                        }
                        return;
                    }
                }
            }
            if depth < 8 {
                if let Some((tbs, tbe, ebs, _)) = inline_ifs.get(&i).copied() {
                    if ebs == usize::MAX {
                        let c = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let test = match c.ty {
                            VType::Int | VType::Float => format!("({})!=0", c.expr),
                            _ => format!("!uf_zero({})", cell_of(&c)),
                        };
                        let inner_t = format!("{}IT{}_", prefix, i);
                        e.push_str(&format!("if({}){{\n", test));
                        emit_range(&mut *e, em, &Scope { start: tbs, end: tbe, prefix: &inner_t, depth: depth + 1, reg: reg, arr_ptr: arr_ptr, shared_hoist: shared_hoist, suppress_flush: true });
                        e.push_str("}\n");
                        return;
                    }
                }
            }
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            // The analysis suppressed this if's PushAddr (it marked the
            // construct inlinable), but depth >= 8 declined the inline —
            // the generic path below pops the address, so re-push it.
            if depth >= 8 {
                if let Some((tbs, _, _, _)) = inline_ifs.get(&i).copied() {
                    e.push_str(&format!("pushfn(cx,(void*)&&{},{},\"{}\");", addr_lab(start, end, prefix, tbs), fn_meta(p, tbs).0, fn_meta(p, tbs).1));
                }
            }
            // v13: the body's declared arity sets the drain point (the
            // caller's cells below the branch's arguments stay put)
            let if_arity = if i > start {
                match &p.ins[i - 1].op {
                    Ins::PushAddr(l) => p.param_count(resolve(l)),
                    _ => 0,
                }
            } else { 0 };
            // v13.2: tail-position if — when everything between this if
            // and the enclosing body's `ret` is just the ret value, the
            // branch target's `ret` RETURNS FROM THE LABEL instead of
            // resuming after the if (early-return idiom):
            //     cond 'go if / X ret / go: ... ret
            // Not-taken falls through to `X ret`; taken runs `go`, whose
            // ret pops the label's call continuation. Without this the
            // taken path would resume at K and unconditionally run
            // `X ret`, clobbering the target's value. Only in REAL bodies
            // (top level or outlined functions): inside inlined loop
            // bodies a target's `ret` means "continue the loop", and the
            // resume-after-if semantics must stand.
            let mut tail_if = false;
            if prefix.is_empty() || prefix.starts_with("OB") {
                let mut j = i + 1;
                while j < p.ins.len() {
                    match &p.ins[j].op {
                        Ins::Flush | Ins::PushI(_) | Ins::PushF(_) | Ins::LocalGetI(_) | Ins::LocalGet(_) | Ins::GetV(_) => { j += 1; }
                        Ins::Ret => { tail_if = true; break; }
                        _ => break,
                    }
                }
            }
            if tail_if {
                // v16.1: the cond may be a plain value or a fn cell —
                // a fn cell is CALLED (arity 0) and its return tested
                e.push_str(&format!(
                    "{{const void* b=uf_fn_addr(pop(cx));Cell c=pop(cx);if(c.tag==T_FN){{uf_cspush(cx,&&KF_{}{},cx->sp);goto *uf_fn_addr(c);KF_{}{}:;c=pop(cx);}}if(uf_truthy(c))goto *b;}}\n",
                    prefix, i, prefix, i
                ));
            } else {
                e.push_str(&format!(
                    "{{const void* b=uf_fn_addr(pop(cx));Cell c=pop(cx);if(c.tag==T_FN){{uf_cspush(cx,&&KF_{}{},cx->sp);goto *uf_fn_addr(c);KF_{}{}:;c=pop(cx);}}if(uf_truthy(c)){{uf_cspush(cx,&&K_{}{},cx->sp>{}?cx->sp-{}:0);goto *b;K_{}{}:;}}}}\n",
                    prefix, i, prefix, i,
                    prefix, i, if_arity, if_arity, prefix, i
                ))
            }
        }
        Ins::IfElse => {
            if depth < 8 {
                if let Some((tbs, tbe, ebs, ebe)) = inline_ifs.get(&i).copied() {
                    let c = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                    let test = match c.ty {
                        VType::Int | VType::Float => format!("({})!=0", c.expr),
                        _ => format!("!uf_zero({})", cell_of(&c)),
                    };
                    let inner_t = format!("{}IT{}_", prefix, i);
                    let inner_e = format!("{}IE{}_", prefix, i);
                    e.push_str(&format!("if({}){{\n", test));
                    emit_range(&mut *e, em, &Scope { start: tbs, end: tbe, prefix: &inner_t, depth: depth + 1, reg: reg, arr_ptr: arr_ptr, shared_hoist: shared_hoist, suppress_flush: true });
                    e.push_str("}else{\n");
                    emit_range(&mut *e, em, &Scope { start: ebs, end: ebe, prefix: &inner_e, depth: depth + 1, reg: reg, arr_ptr: arr_ptr, shared_hoist: shared_hoist, suppress_flush: true });
                    e.push_str("}\n");
                    return;
                }
            }
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            // Both branch PushAddrs were suppressed by the inlining
            // analysis; at depth >= 8 the generic path pops them, so
            // re-push then/else in the order it expects (else on top).
            if depth >= 8 {
                if let Some((tbs, _, ebs, _)) = inline_ifs.get(&i).copied() {
                    e.push_str(&format!(
                        "pushfn(cx,(void*)&&{},{},\"{}\");pushfn(cx,(void*)&&{},{},\"{}\");",
                        addr_lab(start, end, prefix, tbs), fn_meta(p, tbs).0, fn_meta(p, tbs).1,
                        addr_lab(start, end, prefix, ebs), fn_meta(p, ebs).0, fn_meta(p, ebs).1
                    ));
                }
            }
            // v13: each branch may declare its own arity; the drain point
            // is saved per branch before jumping
            let (th_ar, el_ar) = if i > start {
                match (&p.ins[i - 2].op, &p.ins[i - 1].op) {
                    (Ins::PushAddr(tl), Ins::PushAddr(el)) => (
                        p.param_count(resolve(tl)),
                        p.param_count(resolve(el)),
                    ),
                    _ => (0, 0),
                }
            } else { (0, 0) };
            // v13: if the if_else is the last instruction of its body (the
            // next instruction is a label target), the continuation must
            // return — otherwise it would fall through into the next
            // label's body. The branch's return value is on the stack
            // (above the body's drain point), so the fallback ret
            // re-returns it. Only in real bodies (top level or outlined) —
            // inside an inlined loop/streaming copy the continuation just
            // falls through to the loop's accumulator pop.
            let mut cont = String::new();
            let cont_ok = (prefix.is_empty() || prefix.starts_with("OB")) && targets.contains(&(i + 1));
            if cont_ok {
                let rv = format!("_rv{}", *vtmp);
                *vtmp += 1;
                let rr = format!("_r{}", *vtmp);
                *vtmp += 1;
                cont.push_str(&format!("Cell {}=(cx->sp>{}&&cx->sp>0)?cx->ds[cx->sp-1]:uf_mki(0);", rv, param_base(prefix)));
                if prefix.starts_with("OB") {
                    cont.push_str(&format!("{{cx->sp=_osp;pushc(cx,{});cx->local_base=cx->local_frames[--cx->local_fsp];return;}}", rv));
                } else {
                    cont.push_str(&format!("{{if(cx->csp==0){{pushc(cx,{});return;}}cx->csp--;const void*{}=cx->cs[cx->csp];cx->sp=cx->rsps[cx->csp];pushc(cx,{});if(!{})return;goto *{};}}", rv, rr, rv, rr, rr));
                }
            }
            e.push_str(&format!(
                "{{const void* el=uf_fn_addr(pop(cx));const void* th=uf_fn_addr(pop(cx));Cell c=pop(cx);if(c.tag==T_FN){{uf_cspush(cx,&&KF_{}{},cx->sp);goto *uf_fn_addr(c);KF_{}{}:;c=pop(cx);}}if(uf_truthy(c)){{uf_cspush(cx,&&K_{}{},cx->sp>{}?cx->sp-{}:0);goto *th;}}else{{uf_cspush(cx,&&K_{}{},cx->sp>{}?cx->sp-{}:0);goto *el;}}K_{}{}:;{}}}\n",
                prefix, i, prefix, i,
                prefix, i, th_ar, th_ar, prefix, i, el_ar, el_ar, prefix, i, cont
            ))
        }
        _ => unreachable!("not handled by emit_branch"),
    }
}

/// Calls and returns: label calls, `ret` (with its list-building and frame epilogue), `goto`, method dispatch, the weave scheduler, vararg C calls, syscalls, extern symbols.
fn emit_call(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
) {
    let p = em.p;
    let targets = em.targets;
    let outlined_bodies = em.outlined_bodies;
    let ext_idx = em.ext_idx;
    let debug = em.opts.debug;
    let discard_ret = em.discard_ret;
    let prefix = s.prefix;
    let resolve = |name: &str| -> usize { resolve_in(p, name) };
    match ins {
        Ins::Call(l) => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            // Outlined bodies run as separate C functions; the body computes
            // its own drain target (_osp) from its declared arity. The frame
            // bump is passed in (v14: past the caller's live slots).
            if let Some(&(bs, _be)) = outlined_bodies.get(&i) {
                if debug {
                    e.push_str(&format!("cx->call_pcs[cx->call_csp++]={};", bs));
                }
                let caller_n = p.frame_size(p.ins[i].body);
                e.push_str(&format!("uf_ob_{}(cx,{});\n", bs, caller_n));
                return;
            }
            // v13: save the caller's data-stack pointer just below the
            // arguments (clamped to 0). The callee's RET restores sp to
            // this value and pushes the single return value, so the call
            // boundary is self-contained (stack draining).
            // v14: the callee frame is pushed past the CALLER's live
            // slots (its body's local count), not by the callee's own
            // count — the old bump let small callees alias the caller's
            // locals (v13's documented "callee-frame overlap").
            let target_pc = resolve(l);
            let arity = p.param_count(target_pc);
            let caller_n = p.frame_size(p.ins[i].body);
            let call_pc_push = if debug { format!("cx->call_pcs[cx->call_csp++]={};", target_pc) } else { String::new() };
            let call_pc_pop = if debug { "cx->call_csp--;".to_string() } else { String::new() };
            e.push_str(&format!(
                "cx->local_frames[cx->local_fsp++]=cx->local_base;cx->local_base+={};{}uf_cspush(cx,&&K_{}{},cx->sp>{}?cx->sp-{}:0);goto L_{};K_{}{}:;cx->local_base=cx->local_frames[--cx->local_fsp];{}\n",
                caller_n,
                call_pc_push,
                prefix,
                i,
                arity,
                arity,
                target_pc,
                prefix,
                i,
                call_pc_pop
            ))
        }
        Ins::Ret => {
            // v13: return-value rules, then stack draining.
            //   * vstack holds exactly one value  -> return it
            //   * vstack holds several            -> build a list, return it
            //   * vstack empty                    -> return the top of the
            //     real stack above the frame base (v12-style bare `ret`
            //     compat), else null
            // The return value is computed into a C temp first (the real
            // stack is still available for the fallback read), then the
            // data stack is drained back to the caller's saved pointer and
            // the return value is pushed on top.
            let vals = std::mem::take(&mut *vstack);
            vdiscard(&mut *e, &mut *vstack, &mut *vcache);
            let outlined = prefix.starts_with("OB");
            let base = if outlined { "_osp" } else { "(cx->csp>0?cx->rsps[cx->csp-1]:0)" };
            let rv = format!("_rv{}", *vtmp);
            *vtmp += 1;
            let rr = format!("_r{}", *vtmp);
            *vtmp += 1;
            let mut pre = String::new();
            if vals.is_empty() {
                // real-stack fallback, read before the drain changes sp
                pre.push_str(&format!("Cell {}=(cx->sp>{}&&cx->sp>0)?cx->ds[cx->sp-1]:uf_mki(0);", rv, base));
            } else if vals.len() == 1 {
                let v = &vals[0];
                match v.ty {
                    VType::Unknown | VType::FloatArr | VType::IntArr => pre.push_str(&format!("Cell {}={};", rv, v.expr)),
                    VType::Float => pre.push_str(&format!("Cell {}=uf_mkf({});", rv, v.expr)),
                    VType::Int => pre.push_str(&format!("Cell {}=uf_mki({});", rv, v.expr)),
                }
            } else if let Some(dset) = discard_ret {
                // continuation body (while/for/if): the return is
                // discarded — drop the pass-through leftovers instead of
                // allocating a list per iteration
                let cur = targets.iter().filter(|&&t| t <= i).max().copied();
                if cur.map_or(false, |t| dset.contains(&t)) {
                    pre.push_str(&format!("Cell {}=uf_mki(0);", rv));
                } else {
                for v in &vals {
                    match v.ty {
                        VType::Unknown | VType::FloatArr | VType::IntArr => pre.push_str(&format!("pushc(cx,{});", v.expr)),
                        VType::Float => pre.push_str(&format!("pushf(cx,{});", v.expr)),
                        VType::Int => pre.push_str(&format!("pushi(cx,{});", v.expr)),
                    }
                }
                pre.push_str(&format!("Cell {}=uf_list_build(cx,{});", rv, vals.len()));
                }
            }
            if outlined {
                let pop = if debug { "cx->call_csp--;" } else { "" };
                e.push_str(&format!(
                    "{}{{cx->sp=_osp;pushc(cx,{});cx->local_base=cx->local_frames[--cx->local_fsp];{}return;}}\n",
                    pre, rv, pop
                ));
            } else {
                e.push_str(&format!(
                    "{}{{if(cx->csp==0){{pushc(cx,{});return;}}cx->csp--;const void*{}=cx->cs[cx->csp];cx->sp=cx->rsps[cx->csp];pushc(cx,{});if(!{})return;goto *{};}}\n",
                    pre, rv, rr, rv, rr, rr
                ));
            }
        }
        Ins::Goto(l) => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            e.push_str(&format!("goto {};\n", plab(prefix, resolve(l))))
        }
        // v10 structured control flow: operands are code addresses on the
        // ds, CALLed via the threaded call stack (like FOR's path).
        Ins::Send => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            // v16 methods: pop the selector, pop the receiver, compute
            // its dispatch key (typeof-style: handle header tag, or
            // 1000+struct-id for objects, or the scalar cell tag), look
            // up (key, selector) in uf_mt, and call with the receiver
            // pushed back — the frame drains below the method's declared
            // arity, so the receiver binds the FIRST declared parameter
            // (Python-self style) and any args below it bind in caller
            // order. The callee frame is pushed past the CALLER's live
            // slots exactly like Call — without the bump, the method's
            // parameter binds land on the caller's local slots.
            let caller_n = p.frame_size(p.ins[i].body);
            e.push_str(&format!(
            "{{cx->local_frames[cx->local_fsp++]=cx->local_base;cx->local_base+={};int64_t mid=pop(cx).i;Cell rc=pop(cx);int64_t tk;if(rc.tag==T_PTR){{if(!rc.i)tk=2;else{{Hdr*a=uf_gc_find((void*)rc.i);tk=a?((a->tag==HT_OBJ)?1000+(int64_t)a->len:(int64_t)a->tag):2;}}}}else tk=(int64_t)rc.tag;int64_t ar=1;const void*lab=0;const char*mn=0;for(unsigned long q=0;q<sizeof(uf_mt)/sizeof(uf_mt[0]);q++)if(uf_mt[q].tk==tk&&uf_mt[q].mh==mid){{lab=uf_mt[q].lab;ar=uf_mt[q].ar;mn=uf_mt[q].nm;break;}}if(!lab){{pushc(cx,rc);if(uf_send_builtin(cx,mid))goto K_{}{};const char*sn=0;for(unsigned long q=0;q<sizeof(uf_mt)/sizeof(uf_mt[0]);q++)if(uf_mt[q].mh==mid){{sn=uf_mt[q].nm;break;}}uf_die_send(sn,mid,tk);}}pushc(cx,rc);uf_cspush(cx,&&K_{}{},cx->sp>=ar?cx->sp-ar:0);goto *lab;K_{}{}:;cx->local_base=cx->local_frames[--cx->local_fsp];}}\n",
            caller_n, prefix, i, prefix, i, prefix, i
            ))
        }
        Ins::Weave(tasks) => {
            vdiscard(&mut *e, &mut *vstack, &mut *vcache);
            let n = tasks.len();
            e.push_str(&format!("{{WeaveTask uf_wt[{}];\n", n));
            for (k, t) in tasks.iter().enumerate() {
                let ins: Vec<String> = t.inputs.iter().map(|j| j.to_string()).collect();
                e.push_str(&format!("int uf_wi{}[]={{{}}};\n", k, ins.join(",")));
                e.push_str(&format!(
                    "uf_wt[{}]=(WeaveTask){{{}, {}, uf_wi{}, {}, {{0,0}}, 0, 0,0,0,0,0}};\n",
                    k,
                    t.pc,
                    t.inputs.len(),
                    k,
                    t.count
                ));
            }
            e.push_str(&format!("uf_weave(cx,uf_wt,{},nk_run);\n", n));
            for (k, t) in tasks.iter().enumerate() {
                e.push_str(&format!("uf_sh_set(&var_{},uf_wt[{}].result);\n", t.name, k));
            }
            e.push_str(&format!("pushc(cx,uf_wt[{}].result);\n", n - 1));
            e.push_str("}\n");
        }
        Ins::CallExt(ii) => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            let im = &p.imports[*ii];
            e.push_str(&format!("uf_cur_op=\"{}\";", im.name));
            e.push_str(&gen_call_ext(im, &format!("uf_im{}", ii)));
        }
        Ins::Sys(arity) => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            e.push_str("{int64_t num=pop(cx).i;");
            for k in (0..*arity).rev() {
                e.push_str(&format!("int64_t sa{}=pop(cx).i;", k));
            }
            if *arity == 0 {
                e.push_str("pushi(cx,syscall(num));");
            } else {
                let args: Vec<String> = (0..*arity).map(|k| format!("sa{}", k)).collect();
                e.push_str(&format!("pushi(cx,syscall(num,{}));", args.join(",")));
            }
            e.push_str("}\n");
        }
        Ins::Extern(name) => {
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            let xi = ext_idx[name.as_str()];
            e.push_str(&format!("pushp(cx,(void*)&uf_x{});\n", xi));
        }
        _ => unreachable!("not handled by emit_call"),
    }
}

/// Variables: shared stores/loads (seqlocked cells, with the loop-hoisted cache), atomic adds, and resolved local slots.
fn emit_var(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
) {
    let p = em.p;
    let shared_types = em.shared_types;
    let local_types = em.local_types;
    let prefix = s.prefix;
    let reg = s.reg;
    let arr_ptr = s.arr_ptr;
    let shared_hoist = s.shared_hoist;
    match ins {
        Ins::SetV(v) => {
            let par_off = p.ins[i].param_guard;
            let is_param_bind = par_off.is_some();
            let t = if let Some(off) = par_off {
                let base = param_base(prefix);
                let tmp = format!("_pp{}", *vtmp);
                *vtmp += 1;
                e.push_str(&format!("Cell {}=(cx->sp>{}&&cx->sp>0)?pop(cx):({},uf_mki(0));", tmp, base_off(base, off), sb_die_expr(p, i)));
                VEntry { expr: tmp.clone(), ty: VType::Unknown }
            } else {
                vpop(&mut *e, &mut *vstack, &mut *vtmp)
            };
            // Sequential-loop scalar cache: a hoisted Int/Float lives in a
            // C local; write the seqlock cell once at loop exit. Threaded
            // TUs never populate those hoists (see tu_has_threads).
            if let Some((expr, ty)) = shared_hoist.get(v) {
                match ty {
                    VType::Int => {
                        let rhs = if t.ty == VType::Int { t.expr.clone() } else { format!("uf_i({})", cell_of(&t)) };
                        e.push_str(&format!("{}={};", expr, rhs));
                        // v16: pass-through — the stored value stays live
                        vpush(&mut *e, &mut *vstack, &mut *vtmp, expr, VType::Int);
                        return;
                    }
                    VType::Float => {
                        e.push_str(&format!("{}={};", expr, f64_expr(&t)));
                        // v16: pass-through — the stored value stays live
                        vpush(&mut *e, &mut *vstack, &mut *vtmp, expr, VType::Float);
                        return;
                    }
                    _ => {}
                }
            }
            // v14: shared writes are atomic and write-through (never
            // cached — another thread may write between statements).
            let cell_expr = match t.ty {
                VType::Unknown | VType::FloatArr | VType::IntArr => t.expr.clone(),
                VType::Float => format!("uf_mkf({})", t.expr),
                VType::Int => format!("uf_mki({})", t.expr),
            };
            let tmp = format!("t{}", *vtmp);
            *vtmp += 1;
            e.push_str(&format!(
                "Cell {}={};uf_sh_set(&var_{},{});",
                tmp, cell_expr, v, tmp
            ));
            // v15.1: stores pass through everywhere (local and shared
            // alike). The stored value stays live as the operand; param
            // binds (the record's `param_guard`) still consume.
            if !is_param_bind {
                vstack.push(t);
            }
        }
        Ins::GetV(v) => {
            // Loop-hoisted snapshot: the enclosing non-escapable while/for
            // proved this shared var is not written in the body, so one
            // seqlock read at entry is enough. Typed Int/Float unwraps
            // are safe here because shared_types committed a scalar.
            if let Some((expr, ty)) = shared_hoist.get(v) {
                vstack.push(VEntry { expr: expr.clone(), ty: *ty });
                return;
            }
            // Snapshot read (seqlock). Array handles can be typed so
            // get/set specialize; scalar Int/Float stay Cells — a slot
            // initialized with `0 x!` and later holding a float must not
            // be unwrapped with uf_i.
            let get = format!("uf_sh_get(&var_{})", v);
            match shared_types.get(v).copied().unwrap_or(VType::Unknown) {
                ty @ (VType::IntArr | VType::FloatArr) => {
                    vpush(&mut *e, &mut *vstack, &mut *vtmp, &get, ty);
                }
                _ => {
                    vpush_cell(&mut *e, &mut *vstack, &mut *vtmp, &get);
                }
            }
        }
        Ins::AtomicAdd(v, inc) => {
            if let Some((expr, ty)) = shared_hoist.get(v) {
                if *ty == VType::Int {
                    if *inc {
                        e.push_str(&format!("{}++;", expr));
                    } else {
                        let d = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        let delta = if d.ty == VType::Int { d.expr.clone() } else { format!("uf_i({})", cell_of(&d)) };
                        e.push_str(&format!("{}+={};", expr, delta));
                    }
                    vpush(&mut *e, &mut *vstack, &mut *vtmp, expr, VType::Int);
                    return;
                }
                if *ty == VType::Float {
                    if *inc {
                        e.push_str(&format!("{}+=1.0;", expr));
                    } else {
                        let d = vpop(&mut *e, &mut *vstack, &mut *vtmp);
                        e.push_str(&format!("{}+={};", expr, f64_expr(&d)));
                    }
                    vpush(&mut *e, &mut *vstack, &mut *vtmp, expr, VType::Float);
                    return;
                }
            }
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            if *inc {
                e.push_str(&format!(
                    "uf_cur_op=\"atomic_add\";{{Cell _n=uf_sh_add1(&var_{});pushc(cx,_n);}}\n",
                    v
                ));
            } else {
                e.push_str(&format!(
                    "uf_cur_op=\"atomic_add\";{{Cell _d=pop(cx);Cell _n=uf_sh_add(&var_{},_d);pushc(cx,_n);}}\n",
                    v
                ));
            }
        }
        Ins::LocalSetI(id) => {
            // v13: param pops (instruction pcs recorded by the parser) pop
            // with a guard against the caller's saved stack pointer, so
            // missing arguments bind null instead of underflowing. They are
            // not pass-through.
            let par_off = p.ins[i].param_guard;
            let is_param_bind = par_off.is_some();
            let t = if let Some(off) = par_off {
                let base = param_base(prefix);
                let tmp = format!("_pp{}", *vtmp);
                *vtmp += 1;
                e.push_str(&format!("Cell {}=(cx->sp>{}&&cx->sp>0)?pop(cx):({},uf_mki(0));", tmp, base_off(base, off), sb_die_expr(p, i)));
                VEntry { expr: tmp.clone(), ty: VType::Unknown }
            } else {
                vpop(&mut *e, &mut *vstack, &mut *vtmp)
            };
            if let Some((name, ty)) = reg.get(id) {
                // Register-cached slot: raw C assignment, no memory traffic
                let rhs = if *ty == VType::Int {
                    match t.ty {
                        VType::Int => t.expr.clone(),
                        _ => format!("uf_i({})", cell_of(&t)),
                    }
                } else if *ty == VType::Float {
                    f64_expr(&t)
                } else {
                    // Cell-cached numeric slot
                    cell_of(&t)
                };
                e.push_str(&format!("{}={};", name, rhs));
                if !is_param_bind {
                    // v12: assignment is pass-through; leave value on stack
                    vstack.push(VEntry { expr: name.clone(), ty: *ty });
                }
                return;
            }
            match t.ty {
                VType::Unknown | VType::FloatArr | VType::IntArr => {
                    e.push_str(&format!("cx->locals[cx->local_base+{}]={};", id, t.expr));
                }
                VType::Float => {
                    e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mkf({});", id, t.expr));
                }
                VType::Int => {
                    e.push_str(&format!("cx->locals[cx->local_base+{}]=uf_mki({});", id, t.expr));
                }
            }
            if !is_param_bind {
                // v12: assignment is pass-through; leave value on stack
                vstack.push(t);
            }
        }
        Ins::LocalGetI(id) => {
            if let Some((name, ty)) = reg.get(id) {
                // Register-cached slot: plain C local read
                vstack.push(VEntry { expr: name.clone(), ty: *ty });
                return;
            }
            let key = p.ins[i].body * 1000000 + id;
            let ty = local_types.get(&key).copied().unwrap_or(VType::Unknown);
            match ty {
                VType::Unknown => {
                    vpush_cell(&mut *e, &mut *vstack, &mut *vtmp,
                        &format!("cx->locals[cx->local_base+{}]", id));
                }
                VType::Float => {
                    vpush(&mut *e, &mut *vstack, &mut *vtmp,
                        &format!("uf_f(cx->locals[cx->local_base+{}])", id), VType::Float);
                }
                VType::Int => {
                    vpush(&mut *e, &mut *vstack, &mut *vtmp,
                        &format!("uf_i(cx->locals[cx->local_base+{}])", id), VType::Int);
                }
                VType::FloatArr | VType::IntArr => {
                    let slot_expr = format!("cx->locals[cx->local_base+{}]", id);
                    if arr_ptr.contains_key(&slot_expr) {
                        // Loop-hoisted pointer exists: push raw expression
                        // (not a temp) so vget's arr_ptr lookup matches
                        vstack.push(VEntry { expr: slot_expr, ty });
                    } else {
                        vpush(&mut *e, &mut *vstack, &mut *vtmp, &slot_expr, ty);
                    }
                }
            }
        }
        // Unresolved locals (should have been resolved by resolve_locals)
        Ins::LocalSet(n) => panic!("unresolved local {} at pc {}", n, i),
        Ins::LocalGet(n) => panic!("unresolved local {} at pc {}", n, i),
        _ => unreachable!("not handled by emit_var"),
    }
}

/// List and dict literals: the start marker saves the data-stack pointer, the literal builds the container from the cells above it.
fn emit_container(
    e: &mut String,
    i: usize,
    ins: &Ins,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
    vtmp: &mut usize,
    lit_starts: &mut Vec<(usize, usize)>,
) {
    let p = em.p;
    let suppress_flush = s.suppress_flush;
    match ins {
        Ins::Flush => {
            // v13: ret-operand boundary — spill the vstack to the real
            // stack so the ret's count rule sees only the operand's values
            if !suppress_flush {
                vflush(&mut *e, &mut *vstack, &mut *vcache);
            }
        }
        Ins::ListStart | Ins::DictStart => {
            // v13: save the ds pointer at the literal start. Values pushed
            // before the literal (e.g. earlier dict key/values) are flushed
            // to the real stack FIRST, so the saved pointer sits below the
            // literal's own cells and the closing build counts only them.
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            let t = *vtmp;
            *vtmp += 1;
            e.push_str(&format!("long _ls{}=cx->sp;", t));
            lit_starts.push((i, t));
        }
        Ins::ListLit => {
            // v13: [expr ...] — flush the element values to the real stack
            // (rooted against GC), build the list from the cells above the
            // saved literal start, and keep the handle on the virtual stack
            // so nested literals work
            let vals = std::mem::take(&mut *vstack);
            for v in &vals {
                match v.ty {
                    VType::Unknown | VType::FloatArr | VType::IntArr => e.push_str(&format!("pushc(cx,{});", v.expr)),
                    VType::Float => e.push_str(&format!("pushf(cx,{});", v.expr)),
                    VType::Int => e.push_str(&format!("pushi(cx,{});", v.expr)),
                }
            }
            // the matching start is static; its C temp is what the builder needs
            let start = {
                let k = lit_starts.iter().rposition(|(pc, _)| Some(*pc) == p.ins[i].lit_start).expect("ListLit without ListStart");
                lit_starts.remove(k).1
            };
            let tmp = format!("t{}", *vtmp);
            *vtmp += 1;
            e.push_str(&format!("Cell {}=uf_list_build(cx,cx->sp-_ls{});", tmp, start));
            vstack.push(VEntry { expr: tmp.clone(), ty: VType::Unknown });
        }
        Ins::DictLit => {
            // v13: { k v ... } — alternating key/value cells above the start
            let vals = std::mem::take(&mut *vstack);
            for v in &vals {
                match v.ty {
                    VType::Unknown | VType::FloatArr | VType::IntArr => e.push_str(&format!("pushc(cx,{});", v.expr)),
                    VType::Float => e.push_str(&format!("pushf(cx,{});", v.expr)),
                    VType::Int => e.push_str(&format!("pushi(cx,{});", v.expr)),
                }
            }
            let start = {
                let k = lit_starts.iter().rposition(|(pc, _)| Some(*pc) == p.ins[i].lit_start).expect("DictLit without DictStart");
                lit_starts.remove(k).1
            };
            let tmp = format!("t{}", *vtmp);
            *vtmp += 1;
            e.push_str(&format!("Cell {}=uf_dict_build(cx,cx->sp-_ls{});", tmp, start));
            vstack.push(VEntry { expr: tmp.clone(), ty: VType::Unknown });
        }
        _ => unreachable!("not handled by emit_container"),
    }
}
/// The fused-compute dispatches that may precede an instruction: the weave-task
/// GPU kernel at a compilable task's entry, and an elementwise region's guarded
/// fast path at the region head. Both leave their block in `e`; the ordinary
/// emission below is the decline path.
fn emit_fused_compute(
    e: &mut String,
    i: usize,
    em: &Emitter,
    s: &Scope,
    vstack: &mut Vec<VEntry>,
    vcache: &mut Vec<(String, String, bool)>,
) {
    let p = em.p;
    let shared_types = em.shared_types;
    let local_types = em.local_types;
    let gpu = em.gpu;
    let end = s.end;
    let prefix = s.prefix;
    let depth = s.depth;
    // v13.1: fused weave-task GPU dispatch. At a compilable task's entry,
    // try one kernel launch over the task's inputs (peeked from the ds);
    // on success perform the ret epilogue (drain to the caller's saved
    // sp, jump back), on decline fall through to the CPU body below.
    if let Some((kidx, nin)) = gpu.task_kernel_at(i) {
        vflush(&mut *e, &mut *vstack, &mut *vcache);
        e.push_str(&format!(
            "{{uf_cur_op=\"task_gpu\";Cell _g=uf_gpu_task(cx,{},{});if(!(_g.tag==T_INT&&!_g.i)){{{{if(cx->csp==0){{pushc(cx,_g);return;}}cx->csp--;const void* _gr=cx->cs[cx->csp];cx->sp=cx->rsps[cx->csp];pushc(cx,_g);if(!_gr)return;goto *_gr;}}}}}}\n",
            kidx, nin
        ));
    }
    // v13.2: elementwise region fusion (top-level flow only — regions in
    // inlined loops / outlined bodies are not analyzed). One guarded block
    // at the region head: GPU kernel try, then a raw f64 C loop, else the
    // per-op code below runs. Success binds the live-out locals and jumps
    // past the region instructions (which stay emitted as the decline path).
    // Skip scalar Int/Float inputs: the fused path is for float arrays,
    // and probing it on `i++` / `d-1` is pure overhead (always declines).
    if prefix.is_empty() && depth == 0 && i + 1 < end {
        if let Some(rg) = gpu.region_at(i) {
            let scalar_inputs = !rg.inputs.is_empty() && rg.inputs.iter().all(|inp| match inp {
                crate::compute::RegionInput::Local(id) => {
                    let key = p.ins[i].body * 1000000 + *id;
                    matches!(local_types.get(&key), Some(VType::Int) | Some(VType::Float))
                }
                crate::compute::RegionInput::Global(name) => {
                    matches!(shared_types.get(name), Some(VType::Int) | Some(VType::Float))
                }
            });
            if !scalar_inputs {
            let n = rg.inputs.len();
            let nk = rg.out_locals.len();
            // int-typed inputs can never take the float64 fused kernel —
            // skip the per-iteration GPU try (the call overhead itself
            // costs measurable time in hot loops)
            let int_inputs = n > 0 && rg.inputs.iter().all(|inp| match inp {
                crate::compute::RegionInput::Local(id) => {
                    let key = p.ins[i].body * 1000000 + *id;
                    matches!(local_types.get(&key), Some(VType::Int) | Some(VType::IntArr))
                }
                crate::compute::RegionInput::Global(name) => {
                    matches!(shared_types.get(name), Some(VType::Int) | Some(VType::IntArr))
                }
            });
            vflush(&mut *e, &mut *vstack, &mut *vcache);
            e.push_str("{uf_cur_op=\"region\";Cell _ri[");
            e.push_str(&format!("{}", n));
            e.push_str("]={");
            for (k, inp) in rg.inputs.iter().enumerate() {
                if k > 0 { e.push_str(","); }
                match inp {
                    crate::compute::RegionInput::Local(id) => {
                        e.push_str(&format!("cx->locals[cx->local_base+{}]", id));
                    }
                    crate::compute::RegionInput::Global(name) => {
                        e.push_str(&format!("uf_sh_get(&var_{})", name));
                    }
                }
            }
            e.push_str("};Cell _ro[");
            e.push_str(&format!("{}", nk));
            e.push_str("];int _fz=0;\n");
            if !int_inputs {
            e.push_str("#ifdef NK_GPU\n");
            // v15 Cat/At guard: slice-bound scalars (rg.guards) must equal
            // the first input's length, and 2n must fit int32 (the shader
            // computes shifted positions in int); otherwise decline
            match &rg.len_shared {
                None if rg.guards.is_empty() => {
                    e.push_str(&format!(
                        "if(uf_region_try({},(int){},(int){},(uint64_t)0,_ri,_ro))_fz=1;\n",
                        rg.kidx, n, nk
                    ));
                }
                None => {
                    e.push_str("{int _gd=(_ri[0].tag==T_PTR);uint64_t _rn=_gd?((Hdr*)(void*)_ri[0].i)->len:0;");
                    for g in &rg.guards {
                        e.push_str(&format!(
                            "{{Cell _gv=uf_sh_get(&var_{});if(_gv.tag!=T_INT||(uint64_t)_gv.i!=_rn)_gd=0;}}",
                            g
                        ));
                    }
                    e.push_str(&format!(
                        "if(_gd&&_rn&&(uint64_t)2*_rn<0x7fffffff&&uf_region_try({},(int){},(int){},(uint64_t)0,_ri,_ro))_fz=1;}}\n",
                        rg.kidx, n, nk
                    ));
                }
                Some(lenvar) => {
                    // generator region: no array inputs; guards[0] is the
                    // length var. A second guard names the INNER loop count:
                    // dispatch length = product, inner count passed to the
                    // kernel (pc.n1) for Dom decomposition. Further guards
                    // must equal the length.
                    e.push_str(&format!(
                        "{{Cell _lv=uf_sh_get(&var_{});int _gd=(_lv.tag==T_INT&&_lv.i>0);uint64_t _rn=_gd?(uint64_t)_lv.i:0;uint64_t _rin=1;",
                        lenvar
                    ));
                    if rg.guards.len() >= 2 {
                        e.push_str(&format!(
                            "{{Cell _iv=uf_sh_get(&var_{});if(_iv.tag==T_INT&&_iv.i>0){{_rin=(uint64_t)_iv.i;_rn=_rn*_rin;}}else _gd=0;}}",
                            rg.guards[1]
                        ));
                    }
                    for g in rg.guards.iter().skip(2) {
                        e.push_str(&format!(
                            "{{Cell _gv=uf_sh_get(&var_{});if(_gv.tag!=T_INT||(uint64_t)_gv.i!=_rn)_gd=0;}}",
                            g
                        ));
                    }
                    e.push_str(&format!(
                        "if(_gd&&_rn&&(uint64_t)2*_rn<0x7fffffff&&uf_region_try2({},(int){},(uint64_t)_rn,(uint64_t)_rin,_ri,_ro))_fz=1;}}\n",
                        rg.kidx, nk
                    ));
                }
            }
            e.push_str("#endif\n");
            }
            if let Some(lenvar) = &rg.len_shared {
                if rg.guards.len() >= 2 {
                    e.push_str(&format!(
                        "if(!_fz){{Cell _lv=uf_sh_get(&var_{});Cell _iv=uf_sh_get(&var_{});int _ok=(_lv.tag==T_INT&&_iv.tag==T_INT&&_lv.i>0&&_iv.i>0);uint64_t _n=_ok?((uint64_t)_lv.i*(uint64_t)_iv.i):0;uint64_t _dom1=_ok?(uint64_t)_iv.i:1;\n",
                        lenvar, rg.guards[1]
                    ));
                } else {
                    e.push_str(&format!(
                        "if(!_fz){{Cell _lv=uf_sh_get(&var_{});uint64_t _n=(_lv.tag==T_INT&&(uint64_t)_lv.i<0x7fffffff)?(uint64_t)_lv.i:0;int _ok=(_n>0);uint64_t _dom1=1;\n",
                        lenvar
                    ));
                }
            } else {
                e.push_str("if(!_fz){Hdr*_h[7];uint64_t _n=~(uint64_t)0;int _ok=1;\n");
                e.push_str(&format!(
                    "for(int _j=0;_j<{};_j++){{_h[_j]=(_ri[_j].tag==T_PTR)?(Hdr*)(void*)_ri[_j].i:0;if(!_h[_j]||_h[_j]->ety!=1||_h[_j]->tag==HT_MAT){{_ok=0;break;}}if(_n==~(uint64_t)0)_n=_h[_j]->len;else if(_h[_j]->len!=_n)_ok=0;}}\n",
                    n
                ));
            }
            e.push_str("if(_ok&&_n){Hdr*_r[4];");
            if rg.len_shared.is_some() {
                for j in 0..nk {
                    e.push_str(&format!("_r[{j}]=uf_gc_tensor_new(_n);UF_PROTECT(&_r[{j}]);", j = j));
                }
            } else {
                for j in 0..nk {
                    e.push_str(&format!("_r[{j}]=uf_arr_like(_h[0],_n);UF_PROTECT(&_r[{j}]);", j = j));
                }
            }
            e.push_str("\n");
            for k in 0..n {
                e.push_str(&format!(
                    "const double* __restrict _a{k}=(const double* __restrict)uf_data(_h[{k}]);",
                    k = k
                ));
            }
            for j in 0..nk {
                e.push_str(&format!(
                    "double* __restrict _o{j}=(double* __restrict)uf_data(_r[{j}]);",
                    j = j
                ));
            }
            e.push_str("\nfor(uint64_t _i=0;_i<_n;_i++){");
            for k in 0..n {
                e.push_str(&format!("double _v{0}=_a{0}[_i];", k));
            }
            for (j, cexpr) in rg.c_exprs.iter().enumerate() {
                e.push_str(&format!("_o{j}[_i]={ce};", j = j, ce = cexpr));
            }
            e.push_str("}");
            for _ in 0..nk {
                e.push_str("UF_UNPROTECT();");
            }
            for j in 0..nk {
                e.push_str(&format!("_ro[{j}]=uf_mkp(_r[{j}]);", j = j));
            }
            e.push_str("_fz=1;}}\n");
            e.push_str("if(_fz){");
            for (j, bind) in rg.out_locals.iter().enumerate() {
                match bind {
                    crate::compute::OutBind::Local(id) => {
                        e.push_str(&format!(
                            "cx->locals[cx->local_base+{}]=_ro[{}];",
                            id, j
                        ));
                    }
                    crate::compute::OutBind::Shared(name) => {
                        e.push_str(&format!(
                            "uf_sh_set(&var_{},_ro[{}]);",
                            name, j
                        ));
                    }
                    crate::compute::OutBind::Sum(name) => {
                        // slot += sum of the per-element output (sequential
                        // element order — same accumulation order as the
                        // per-op atomic adds)
                        e.push_str(&format!(
                            "{{Hdr* _sh=(Hdr*)(void*)_ro[{}].i;if(_sh&&_sh->ety==1){{double _acc=0;double* _ad=(double*)uf_data(_sh);for(uint64_t _q=0;_q<_sh->len;_q++)_acc+=_ad[_q];uf_sh_set(&var_{},uf_cadd(uf_sh_get(&var_{}),uf_mkf(_acc)));}}}}",
                            j, name, name
                        ));
                    }
                }
            }
            e.push_str(&format!("goto {};}}}}\n", plab(prefix, rg.end_pc)));
            // leave the block in `e`: the head instruction's normal
            // emission path below appends to `e` and flushes it to `o`
            // once — the block is the guarded fast path, the head (and
            // region body) is the decline path
            }
        }
    }
}

// Pre-pass: determine local variable types by simulating the virtual stack.
// For each call body, tracks what type each LocalSetI stores. If all stores
// to a slot agree, the slot is typed. Conflicts → Unknown.
fn compute_local_types(p: &Program) -> (HashMap<usize, VType>, std::collections::HashSet<usize>, HashMap<String, VType>) {
    // call entries and label pcs are needed again below
    let mut call_entries: std::collections::HashSet<usize> = std::collections::HashSet::new();
    call_entries.insert(0);
    if let Some(el) = &p.entry_label {
        if let Some(&pc) = p.labels.get(el) { call_entries.insert(pc); }
    }
    for ins in p.ops() {
        if let Ins::Call(l) = ins { if let Some(&pc) = p.labels.get(l) { call_entries.insert(pc); } }
    }
    for ins in p.ops() {
        if let Ins::Weave(tasks) = ins { for t in tasks { call_entries.insert(t.pc); } }
    }
    for (_, l) in &p.exports { if let Some(&pc) = p.labels.get(l) { call_entries.insert(pc); } }

    let mut all_label_pcs: Vec<usize> = p.labels.values().copied().collect();
    all_label_pcs.push(0);
    all_label_pcs.sort();
    all_label_pcs.dedup();


    // Continuation labels (PushAddr targets): while/if/for/quotation bodies
    // whose RET returns to a dispatcher that consumes exactly one value.
    // Their RET candidates must drop the top value — it never reaches the
    // function's caller.
    let mut cont_pcs: std::collections::HashSet<usize> = std::collections::HashSet::new();
    for ins in p.ops() {
        if let Ins::PushAddr(t) = ins {
            if let Some(&pc) = p.labels.get(t) { cont_pcs.insert(pc); }
        }
    }

    // For each body, simulate the stack to infer types of LocalSetI operands.
    // Process ALL instructions in the body as one continuous stream — types
    // flow from one continuation label to the next within the same body.

    // Group instruction indices by body, preserving source order
    let mut body_to_ins: HashMap<usize, Vec<usize>> = HashMap::new();
    for i in 0..p.ins.len() {
        body_to_ins.entry(p.ins[i].body).or_default().push(i);
    }
    let bodies: Vec<(usize, Vec<usize>)> = body_to_ins.into_iter().collect();
    // Sort by body start PC for deterministic fixed-point convergence
    let mut bodies = bodies;
    bodies.sort_by_key(|(b, _)| *b);

    // Function prologue: consecutive LocalSetI at a body start pop call
    // parameters (params[0] = top of caller stack, params[1] = next, ...).
    let mut prologue: HashMap<usize, Vec<usize>> = HashMap::new();
    let mut prologue_pcs: std::collections::HashSet<usize> = std::collections::HashSet::new();
    for (body, _) in &bodies {
        let mut params = Vec::new();
        let mut j = *body;
        while j < p.ins.len() {
            if let Ins::LocalSetI(id) = p.ins[j].op {
                params.push(id);
                prologue_pcs.insert(j);
                j += 1;
            } else {
                break;
            }
        }
        prologue.insert(*body, params);
    }

    // Fixed-point iteration: repeat until no type changes.
    // Key is (body_start_pc, slot_id) — slots in different call frames
    // are independent and must not be merged.
    // The OUTER loop adds interprocedural propagation: call-site stack
    // snapshots seed callee parameter slots, and callee RET stacks type
    // the values a CALL leaves on the caller's stack.
    let mut result: HashMap<(usize, usize), VType> = HashMap::new();
    let mut ret_types: HashMap<usize, Vec<VType>> = HashMap::new();
    let mut numeric_slots: std::collections::HashSet<usize> = std::collections::HashSet::new();
    // conflicted: slots with irreconcilable provable store types (sticky).
    // seeded: parameter slots typed by call-site evidence.
    let mut conflicted: std::collections::HashSet<(usize, usize)> = std::collections::HashSet::new();
    let mut seeded: std::collections::HashSet<(usize, usize)> = std::collections::HashSet::new();

    // Pre-seed for-body iteration index slots: the `for` opcode pushes an
    // integer index, so the first LocalSetI at the start of any for-body
    // label receives an Int. This lets register caching fire for loop
    // counters even in continuation bodies (which share the parent
    // function's body key). v16.1: only a compile-time literal count
    // guarantees the index form — a collection (or a dynamic count) may
    // push arbitrary elements, so those bodies stay untyped.
    for j in 1..p.ins.len() {
        if let (Ins::PushAddr(l), Ins::For) = (&p.ins[j - 1].op, &p.ins[j].op) {
            if let Some(&bs) = p.labels.get(l) {
                // v13: only single-parameter bodies receive the loop index as
                // their (single) argument — multi-param bodies bind the index
                // to the first declared parameter, which the reversed emission
                // does not place first.
                if p.param_count(bs) == 1 {
                    let literal_count = j >= 2
                        && matches!(
                            p.ins[j - 2].op,
                            Ins::PushI(_) | Ins::PushF(_)
                        );
                    if !literal_count { continue; }
                    // The first LocalSetI at bs receives the iteration index.
                    if let Some(Ins::LocalSetI(id)) = p.op(bs) {
                        let body = p.ins[bs].body;
                        let key = (body, *id);
                        result.insert(key, VType::Int);
                        seeded.insert(key);
                    }
                }
            }
        }
    }
    // v14: shared-variable types. SetV stores record evidence, GetV reads
    // push the committed type — without this, every shared read is Unknown
    // and call sites degrade callee parameter inference (v13 typed these as
    // top-level local reads).
    let mut shared_types: HashMap<String, VType> = HashMap::new();
    let mut shared_conflicted: std::collections::HashSet<String> = std::collections::HashSet::new();
    let mut changed_outer = true;
    let mut outer_iter = 0;
    while changed_outer && outer_iter < 10 {
        outer_iter += 1;
        changed_outer = false;
        // Parameter slots without call-site evidence stay opaque: in-body
        // stores alone can never prove a parameter's type.
        let mut param_unseeded: std::collections::HashSet<(usize, usize)> = std::collections::HashSet::new();
        for (body, params) in &prologue {
            for &slot in params {
                if !seeded.contains(&(*body, slot)) {
                    param_unseeded.insert((*body, slot));
                }
            }
        }
        // Shared-var evidence accumulates across the inner rounds (GetV
        // pushes refine as shared types commit); committed in the outer tail.
        let mut shared_ev: HashMap<String, Vec<VType>> = HashMap::new();
        let mut shared_poison: std::collections::HashSet<String> = std::collections::HashSet::new();
        // Caller stack snapshots at each CALL (target body pc, stack before
        // the call) and per-body stacks at each RET — recorded during the
        // last inner pass and consumed below.
        let mut call_snaps: Vec<(usize, Vec<VType>)> = Vec::new();
        let mut ret_cands: HashMap<usize, Vec<Vec<VType>>> = HashMap::new();
        // Slots proven to hold only numeric (int/float) cells — no pointers,
        // so they are safe to keep in C locals across loop iterations.
        let mut round_numeric: std::collections::HashSet<usize> = std::collections::HashSet::new();
        let mut changed = true;
        let mut max_iter = 0;
        while changed && max_iter < 20 {
            max_iter += 1;
            changed = false;
            call_snaps.clear();
            ret_cands.clear();
            round_numeric.clear();
            for (body, indices) in &bodies {
            // Simulate with opacity tracking. A stack entry is (type, opaque):
            // "opaque" means the value came from a source the inference cannot
            // see through (globals, extern calls, unknown-ety arrays, stack
            // underflow, unseeded parameters). Storing an opaque value poisons
            // the slot for this round; a slot commits to a type only when ALL
            // its stores carry that exact provable type.
            let mut records: HashMap<usize, Vec<VType>> = HashMap::new();
            let mut poisoned: std::collections::HashSet<usize> = std::collections::HashSet::new();
            let mut type_stack: Vec<(VType, bool)> = Vec::new();
            let mut in_cont = false;

            for &i in indices {
                if call_entries.contains(&i) {
                    in_cont = false;
                } else if cont_pcs.contains(&i) {
                    in_cont = true;
                }
            match &p.ins[i].op {
                Ins::PushI(_) => type_stack.push((VType::Int, false)),
                Ins::PushF(_) => type_stack.push((VType::Float, false)),
                Ins::PushS(_) | Ins::PushAddr(_) => type_stack.push((VType::Unknown, true)),
                Ins::Simple(h) => {
                    let bin = matches!(*h, "op_add"|"op_sub"|"op_mul"|"op_and"|"op_div"|"op_rem"|"op_lt"|"op_gt"|"op_lte"|"op_gte"|"op_eq"|"op_or"|"op_xor"|"op_shr");
                    let un = matches!(*h, "op_inc"|"op_dec"|"op_not");
                    if bin {
                        let b = type_stack.pop().unwrap_or((VType::Unknown, true));
                        let a = type_stack.pop().unwrap_or((VType::Unknown, true));
                        let rt = infer_bin_type(h, a.0, b.0);
                        type_stack.push((rt, rt == VType::Unknown && (a.1 || b.1)));
                    } else if un {
                        let a = type_stack.pop().unwrap_or((VType::Unknown, true));
                        // inc/dec preserve type; others return Int
                        let r = if matches!(*h, "op_inc"|"op_dec") { a.0 } else { VType::Int };
                        type_stack.push((r, r == VType::Unknown && a.1));
                    } else if matches!(*h, "op_drop") {
                        type_stack.pop();
                    } else if matches!(*h, "op_vget"|"op_idx"|"op_get") {
                        type_stack.pop(); // index
                        // Typed array handle means get/vget yields a raw scalar.
                        let hty = type_stack.pop().unwrap_or((VType::Unknown, true));
                        type_stack.push(if hty.0 == VType::FloatArr { (VType::Float, false) } else if hty.0 == VType::IntArr { (VType::Int, false) } else { (VType::Unknown, true) });
                    } else if matches!(*h, "op_vset"|"op_seti"|"op_set") {
                        type_stack.pop(); type_stack.pop(); type_stack.pop();
                    } else if matches!(*h, "op_atoi"|"op_len"|"op_fatoi") {
                        // Result provably Int regardless of input
                        type_stack.pop();
                        type_stack.push((VType::Int, false));
                    } else if matches!(*h, "op_fbyte") {
                        type_stack.pop(); type_stack.pop();
                        type_stack.push((VType::Int, false));
                    } else if matches!(*h, "op_atof"|"op_fatof") {
                        type_stack.pop();
                        type_stack.push((VType::Float, false));
                    } else if matches!(*h, "op_arr"|"op_tensor") {
                        // _array/_tensor <ty>: pops [len_or_list, type-id];
                        // the type-id immediate says the element type (0=int,
                        // 1=float) — a float array is a FloatArr handle
                        type_stack.pop(); // type id
                        type_stack.pop(); // length or list
                        let ety_float = i >= 1 && matches!(&p.ins[i - 1].op, Ins::PushI(1));
                        let ety_int = i >= 1 && matches!(&p.ins[i - 1].op, Ins::PushI(0));
                        if ety_float {
                            type_stack.push((VType::FloatArr, false));
                        } else if ety_int {
                            type_stack.push((VType::IntArr, false));
                        } else {
                            type_stack.push((VType::Unknown, true));
                        }
                    } else if matches!(*h, "op_get") {
                        type_stack.pop(); type_stack.pop();
                        type_stack.push((VType::Unknown, true));
                    } else if matches!(*h, "op_argi") {
                        // ARGI: index -> int (argv[index] parsed as integer)
                        type_stack.pop();
                        type_stack.push((VType::Int, false));
                    } else if matches!(*h, "op_hasargs") {
                        // HASARGS: -> int (1 if any CLI args present)
                        type_stack.push((VType::Int, false));
                    } else if matches!(*h, "op_argv") {
                        type_stack.push((VType::Unknown, true));
                    } else {
                        // Unknown op: flush stack conservatively
                        type_stack.clear();
                    }
                }
                Ins::LocalSetI(id) => {
                    // Float-array handle pattern:
                    //   <len> PushI(1) ARR LocalSetI(id)
                    let mut is_farr = false;
                    if i >= 2 {
                        if let (Ins::PushI(ty), Ins::Simple(h)) = (&p.ins[i-2].op, &p.ins[i-1].op) {
                            if *h == "op_arr" && *ty == 1 { is_farr = true; }
                        }
                    }
                    let mut is_iarr = false;
                    if i >= 2 {
                        if let (Ins::PushI(ty), Ins::Simple(h)) = (&p.ins[i-2].op, &p.ins[i-1].op) {
                            if *h == "op_arr" && *ty == 0 { is_iarr = true; }
                        }
                    }
                    if is_farr {
                        type_stack.pop();
                        records.entry(*id).or_default().push(VType::FloatArr);
                        continue;
                    }
                    if is_iarr {
                        type_stack.pop();
                        records.entry(*id).or_default().push(VType::IntArr);
                        continue;
                    }
                    match type_stack.pop() {
                        None => {
                            // Stack underflow: the value comes from outside the
                            // simulated stream. Prologue pops are the call
                            // parameters — seeded separately, so skip them.
                            if !prologue_pcs.contains(&i) {
                                poisoned.insert(*id);
                            }
                        }
                        Some((t, opq)) => {
                            if t != VType::Unknown {
                                records.entry(*id).or_default().push(t);
                            } else if opq {
                                // Opaque Unknown store (globals/externs/
                                // unseeded params/underflow): must block
                                // committing a concrete type — polymorphic
                                // arithmetic may store array or matrix
                                // handles where a scalar was inferred.
                                poisoned.insert(*id);
                            }
                            // Non-opaque Unknown (e.g. a slot's own
                            // uncommitted read feeding back through `x@ …
                            // x!`): record nothing and let the fixed point
                            // retry once the slot commits — otherwise
                            // self-feeding counters can never converge.
                        }
                    }
                }
                Ins::LocalGetI(id) => {
                    if param_unseeded.contains(&(*body, *id)) {
                        // Unproven parameter: opaque
                        type_stack.push((VType::Unknown, true));
                    } else {
                        let ty = result.get(&(*body, *id)).copied().unwrap_or(VType::Unknown);
                        type_stack.push((ty, false));
                    }
                }
                Ins::SetV(name) => {
                    match type_stack.pop() {
                        Some((t, opq)) => {
                            if t != VType::Unknown {
                                shared_ev.entry(name.clone()).or_default().push(t);
                            } else if opq {
                                shared_poison.insert(name.clone());
                            }
                            // non-opaque Unknown: shared read feeding back —
                            // retry after the shared type commits
                        }
                        None => { shared_poison.insert(name.clone()); }
                    }
                }
                Ins::GetV(name) => {
                    if let Some(&t) = shared_types.get(name) {
                        if t == VType::Unknown {
                            // Committed-Unknown (conflicted): the runtime value
                            // is dynamic — reads are opaque so consumers cannot
                            // commit partial evidence and mis-specialize.
                            type_stack.push((VType::Unknown, true));
                        } else {
                            type_stack.push((t, false));
                        }
                    } else if shared_poison.contains(name) || shared_conflicted.contains(name) {
                        // Poisoned vars never commit (opaque stores, e.g. a
                        // string into an int-initialized shared); every read
                        // must carry the poison downstream.
                        type_stack.push((VType::Unknown, true));
                    } else {
                        type_stack.push((VType::Unknown, false));
                    }
                }
                Ins::AtomicAdd(name, inc) => {
                    // x++ is +1 (Int); x+= takes the delta's type. Mixed
                    // Int/Float evidence promotes the shared cell to Float
                    // (same as uf_sh_add). Poisoning on opaque deltas keeps
                    // `0 uvt!` + float `uvt+=` from committing as Int.
                    let delta_ty = if *inc {
                        VType::Int
                    } else {
                        match type_stack.pop() {
                            Some((t, opq)) => {
                                if t != VType::Unknown {
                                    t
                                } else if opq {
                                    shared_poison.insert(name.clone());
                                    VType::Unknown
                                } else {
                                    VType::Unknown
                                }
                            }
                            None => {
                                shared_poison.insert(name.clone());
                                VType::Unknown
                            }
                        }
                    };
                    if delta_ty != VType::Unknown {
                        shared_ev.entry(name.clone()).or_default().push(delta_ty);
                    }
                    let result_ty = match shared_types.get(name).copied() {
                        Some(t) if t != VType::Unknown => t,
                        _ if delta_ty != VType::Unknown => delta_ty,
                        _ => VType::Unknown,
                    };
                    type_stack.push((result_ty, result_ty == VType::Unknown));
                }
                Ins::Nop | Ins::Strict | Ins::Loose => {}
                Ins::IncLocal(_) | Ins::AddLocal(_) | Ins::IncGlobal(_) | Ins::AddGlobal(_) => {}
                Ins::Ret => {
                    // v13: a body leaves exactly one return value — the top of
                    // the stack (or null), or a fresh list when several values
                    // are named. Continuation RETs feed a dispatcher that
                    // consumes it — drop it from the caller's view.
                    let mut cand: Vec<VType> = if type_stack.len() >= 2 {
                        vec![VType::Unknown] // multi-value ret: a list handle
                    } else {
                        vec![type_stack.last().map(|e| e.0).unwrap_or(VType::Unknown)]
                    };
                    if in_cont && !cand.is_empty() { cand.pop(); }
                    ret_cands.entry(*body).or_default().push(cand);
                    type_stack.clear();
                }
                Ins::If | Ins::IfElse | Ins::While | Ins::For | Ins::Break | Ins::Cont | Ins::Goto(_) => {
                    type_stack.clear();
                }
                Ins::Call(l) => {
                    if let Some(&tpc) = p.labels.get(l) {
                        call_snaps.push((tpc, type_stack.iter().map(|e| e.0).collect()));
                        if let Some(rts) = ret_types.get(&tpc) {
                            // Model the call: callee pops its prologue params
                            // and pushes its (previously inferred) returns.
                            let np = prologue.get(&tpc).map(|v| v.len()).unwrap_or(0);
                            for _ in 0..np { type_stack.pop(); }
                            for &t in rts { type_stack.push((t, t == VType::Unknown)); }
                        } else {
                            // Callee returns not yet known — be conservative
                            type_stack.clear();
                        }
                    } else {
                        type_stack.clear();
                    }
                }
                Ins::CallExt(_) => {
                    type_stack.clear();
                }
                Ins::Sys(_) | Ins::Weave(_) | Ins::Send => { type_stack.clear(); }
                Ins::Flush | Ins::ListStart | Ins::DictStart => { type_stack.clear(); }
                Ins::ListLit | Ins::DictLit => { type_stack.clear(); type_stack.push((VType::Unknown, false)); }
                Ins::Extern(_) => { type_stack.push((VType::Unknown, true)); }
                Ins::LocalSet(_) | Ins::LocalGet(_) => { type_stack.push((VType::Unknown, true)); }
            }
        }

            // Commit slot types from this round's evidence. A slot commits
            // only when every store carries the same provable type; opaque
            // stores block commitment; conflicting provable types poison the
            // slot permanently.
            let mut slots: std::collections::HashSet<usize> = records.keys().copied().collect();
            slots.extend(poisoned.iter().copied());
            for slot in slots {
                let key = (*body, slot);
                if conflicted.contains(&key) { continue; }
                if param_unseeded.contains(&key) { continue; } // params: seeds only
                let known: Vec<VType> = records.get(&slot).cloned().unwrap_or_default();
                if known.is_empty() { continue; } // fully opaque or untouched
                if !poisoned.contains(&slot)
                    && known.iter().all(|&t| t == VType::Int || t == VType::Float)
                {
                    round_numeric.insert(*body * 1000000 + slot);
                }
                // When all stores are numeric (Int and/or Float), promote to
                // Float if any Float is present — Int→Float is lossless, so a
                // slot that receives both is provably Float. Only non-numeric
                // mixing is a genuine conflict.
                let all_numeric = known.iter().all(|&t| t == VType::Int || t == VType::Float);
                if !all_numeric && known.iter().any(|&t| t != known[0]) {
                    // Genuine non-numeric type conflict — permanently Unknown
                    conflicted.insert(key);
                    if result.get(&key).copied() != Some(VType::Unknown) {
                        result.insert(key, VType::Unknown);
                        changed = true;
                    }
                    continue;
                }
                let resolved = if all_numeric && known.iter().any(|&t| t == VType::Float) {
                    VType::Float
                } else {
                    known[0]
                };
                if poisoned.contains(&slot) { continue; } // opaque store present
                // Merge with existing type: numeric types merge to Float
                let cur = result.get(&key).copied();
                let merged = match (cur, resolved) {
                    (None, _) | (Some(VType::Unknown), _) => Some(resolved),
                    (Some(a), b) if a == b => Some(a),
                    (Some(VType::Int), VType::Float) | (Some(VType::Float), VType::Int) => Some(VType::Float),
                    _ => None,
                };
                match merged {
                    None => {
                        conflicted.insert(key);
                        result.insert(key, VType::Unknown);
                        changed = true;
                    }
                    Some(m) if cur == Some(m) => {}
                    Some(m) => {
                        result.insert(key, m);
                        changed = true;
                    }
                }
            }
        }
        }

        // Finalize return-stack types. Dispatcher (continuation) returns are
        // always shorter than real function returns, so merge only the
        // max-length candidates; per position, a known type beats Unknown,
        // two different known types conflict back to Unknown.
        let mut new_ret_types: HashMap<usize, Vec<VType>> = HashMap::new();
        for (body, cands) in &ret_cands {
            if cands.is_empty() { continue; }
            let nvals = cands.iter().map(|c| c.len()).max().unwrap();
            let top: Vec<&Vec<VType>> = cands.iter().filter(|c| c.len() == nvals).collect();
            let mut rt = vec![VType::Unknown; nvals];
            for c in top {
                for k in 0..nvals {
                    if c[k] != VType::Unknown {
                        if rt[k] == VType::Unknown { rt[k] = c[k]; }
                        else if rt[k] != c[k] { rt[k] = VType::Unknown; }
                    }
                }
            }
            new_ret_types.insert(*body, rt);
        }
        if new_ret_types != ret_types {
            ret_types = new_ret_types;
            changed_outer = true;
        }

        // Seed callee parameter slots from call-site stack snapshots.
        // Conflicting call sites poison the slot (left Unknown).
        let mut seeds: HashMap<(usize, usize), VType> = HashMap::new();
        let mut poison: std::collections::HashSet<(usize, usize)> = std::collections::HashSet::new();
        for (tpc, snap) in &call_snaps {
            if let Some(params) = prologue.get(tpc) {
                for (k, &slot) in params.iter().enumerate() {
                    let ty = if snap.len() > k { snap[snap.len() - 1 - k] } else { VType::Unknown };
                    if ty == VType::Unknown { continue; }
                    let key = (*tpc, slot);
                    if poison.contains(&key) { continue; }
                    match seeds.get(&key) {
                        None => { seeds.insert(key, ty); }
                        Some(&prev) if prev == ty => {}
                        _ => { seeds.remove(&key); poison.insert(key); }
                    }
                }
            }
        }
        for (key, ty) in seeds {
            if conflicted.contains(&key) { continue; }
            let cur = result.get(&key).copied().unwrap_or(VType::Unknown);
            if cur == VType::Unknown {
                result.insert(key, ty);
                seeded.insert(key);
                changed_outer = true;
            }
        }
        // Commit shared-var types: same rules as slots — all stores must
        // agree on a provable type; opaque stores block; numeric mixes
        // promote to Float; conflicts stay Unknown permanently.
        {
            let mut names: std::collections::HashSet<String> =
                shared_ev.keys().cloned().collect();
            names.extend(shared_conflicted.iter().cloned());
            for name in names {
                if shared_conflicted.contains(&name) { continue; }
                let known = shared_ev.get(&name).cloned().unwrap_or_default();
                if known.is_empty() { continue; }
                let all_numeric = known.iter().all(|&t| t == VType::Int || t == VType::Float);
                if !all_numeric && known.iter().any(|&t| t != known[0]) {
                    shared_conflicted.insert(name.clone());
                    if shared_types.get(&name) != Some(&VType::Unknown) {
                        shared_types.insert(name, VType::Unknown);
                        changed_outer = true;
                    }
                    continue;
                }
                if shared_poison.contains(&name) { continue; }
                let resolved = if all_numeric && known.iter().any(|&t| t == VType::Float) {
                    VType::Float
                } else {
                    known[0]
                };
                let cur = shared_types.get(&name).copied();
                let merged = match (cur, resolved) {
                    (None, _) | (Some(VType::Unknown), _) => Some(resolved),
                    (Some(a), b) if a == b => Some(a),
                    (Some(VType::Int), VType::Float) | (Some(VType::Float), VType::Int) => Some(VType::Float),
                    _ => None,
                };
                match merged {
                    None => {
                        shared_conflicted.insert(name.clone());
                        shared_types.insert(name, VType::Unknown);
                        changed_outer = true;
                    }
                    Some(m) if cur == Some(m) => {}
                    Some(m) => {
                        shared_types.insert(name, m);
                        changed_outer = true;
                    }
                }
            }
        }
        numeric_slots = round_numeric;
    }

    if std::env::var("UF_DEBUG_TYPES").is_ok() {
        let mut dbg: Vec<_> = result.iter().collect();
        dbg.sort_by_key(|(k, _)| *k);
        for ((b, s), t) in dbg {
            eprintln!("TYPE body={} slot={} {:?}", b, s, t);
        }
        eprintln!("prologue: {:?}", prologue);
        eprintln!("conflicted: {:?}", conflicted);
        eprintln!("ret_types: {:?}", ret_types);
        eprintln!("seeded: {:?}", seeded);
    }

    (
        result.into_iter().map(|((b, s), t)| (b * 1000000 + s, t)).collect(),
        numeric_slots,
        shared_types,
    )
}

/// Labels in a fixed (pc, name) order. Every loop over `p.labels` that
/// reaches emitted text goes through this, so hash-map order can never leak
/// into the output (comp/tests/emit_snapshot.sh fails on run-to-run diffs).
pub(crate) fn labels_in_order(p: &Program) -> Vec<(&String, usize)> {
    let mut v: Vec<(&String, usize)> = p.labels.iter().map(|(n, &pc)| (n, pc)).collect();
    v.sort_by_key(|(n, pc)| (*pc, n.as_str()));
    v
}

/// The `(pc, value)` pairs of a pc-keyed table, in pc order (same contract
/// as `labels_in_order`).
fn by_pc<T>(m: &HashMap<usize, T>) -> Vec<(usize, &T)> {
    let mut v: Vec<(usize, &T)> = m.iter().map(|(&pc, t)| (pc, t)).collect();
    v.sort_by_key(|(pc, _)| *pc);
    v
}

/// Translate one analyzed program to C. Pure with respect to its arguments:
/// the same `(p, structs, opts, gpu, runtime_cfg)` always yields the same
/// text (comp/tests/emit_snapshot.sh holds the output byte-for-byte).
pub fn gen(
    p: &Program,
    structs: &StructMap,
    opts: &GenOptions,
    gpu: &GpuPlan,
    runtime_cfg: &str,
    ext_c: &str,
) -> String {
    // continuation-body labels: while/for/if CALL these and discard the
    // return, so a multi-value ret inside one must not build a return list
    // (it cost an allocation per iteration in loop-heavy programs)
    let discard_ret: std::collections::HashSet<usize> = {
        use std::collections::HashSet;
        let mut body_uses: HashMap<String, usize> = HashMap::new();
        let mut all_uses: HashSet<String> = HashSet::new();
        for (i, ins) in p.ops().enumerate() {
            if let Ins::PushAddr(l) = ins {
                all_uses.insert(l.clone());
                let is_body = matches!(
                    p.op(i + 1),
                    Some(Ins::While) | Some(Ins::For) | Some(Ins::If) | Some(Ins::IfElse)
                ) || (matches!(p.op(i + 2), Some(Ins::While))
                    && matches!(p.op(i - 1), Some(Ins::PushAddr(_))));
                if is_body {
                    *body_uses.entry(l.clone()).or_insert(0) += 1;
                }
            }
        }
        let mut discard: HashSet<usize> = HashSet::new();
        for (l, uses) in body_uses.iter() {
            if p.ops().filter(|x| matches!(x, Ins::PushAddr(g) if g == l)).count() == *uses {
                if let Some(&pc) = p.labels.get(l.as_str()) {
                    discard.insert(pc);
                }
            }
        }
        discard
    };
    let mut o = String::new();
    o.push_str(PRELUDE);
    // the uruk build plan's label table (front/uruk.rs): one entry per
    // label, keyed by the bare name a template writes. The declarations
    // precede the extension fragments so labels.c can consume them; the
    // table itself is built inside nk_run, where code addresses exist, and
    // published through these pointers on entry. Only a program with a
    // plan emits any of this — ordinary programs are byte-identical.
    if let Some(plan) = &p.uruk {
        if !plan.labels.is_empty() {
            o.push_str(
                "/* ==== uruk build plan: the application label table ==== */\n\
                 #define UF_URUK_HAS_LTAB 1\n\
                 typedef struct { const char* name; const void* addr; long arity; const char* label; } UrukLabelEntry;\n\
                 static const UrukLabelEntry* uf_uruk_ltab = 0;\n\
                 static long uf_uruk_ltab_n = 0;\n",
            );
        }
    }
    if let Some(plan) = &p.uruk {
        if !plan.actions.is_empty() || !plan.contracts.is_empty() {
            o.push_str(
                "/* ==== uruk boundary contracts ==== */\n\
                 #define UF_URUK_HAS_CONTRACTS 1\n\
                 typedef struct { const char* name; long n; const char* const* params; const char* const* types; const char* const* fields; const char* const* writes; long nwrites; const char* const* jobs; long njobs; } UrukActionContract;\n\
                 static const UrukActionContract* uf_uruk_contracts = 0;\n\
                 static long uf_uruk_contracts_n = 0;\n\
                 typedef struct { const char* label; const char* name; long arity; long nparams; const char* const* params; const char* result; const char* required; int has_min; int64_t min; int has_max; int64_t max; int bounded; } UrukLabelContract;\n\
                 static const UrukLabelContract* const* uf_uruk_label_contracts = 0;\n\
                 static long uf_uruk_label_contracts_n = 0;\n",
            );
        }
    }
    // extension C fragments: after the runtime (all of its internals are in
    // reach), before the program (which calls their ops)
    o.push_str(ext_c);
    // reflection: struct layouts sorted by sid, consumed by op_fields
    let mut by_sid: Vec<(&String, &(Vec<(String, i64)>, i64, i64))> = structs.iter().collect();
    by_sid.sort_by_key(|(_, v)| v.2);
    if !by_sid.is_empty() {
        o.push_str(&format!(
            "static const int64_t uf_sids_v[]={{{}}};\nstatic const int64_t uf_nf_v[]={{{}}};\n",
            by_sid.iter().map(|(_, v)| v.2.to_string()).collect::<Vec<_>>().join(","),
            by_sid.iter().map(|(_, v)| v.0.len().to_string()).collect::<Vec<_>>().join(",")
        ));
        let mut fnames = Vec::new();
        let mut foffs = Vec::new();
        for (i, (_, v)) in by_sid.iter().enumerate() {
            o.push_str(&format!(
                "static const char* uf_f_{}[]={{{}}};\n",
                i,
                v.0.iter().map(|(n, _)| format!("\"{}\"", n)).collect::<Vec<_>>().join(",")
            ));
            o.push_str(&format!(
                "static const int64_t uf_o_{}[]={{{}}};\n",
                i,
                v.0.iter().map(|(_, off)| off.to_string()).collect::<Vec<_>>().join(",")
            ));
            fnames.push(format!("uf_f_{}", i));
            foffs.push(format!("uf_o_{}", i));
        }
        o.push_str(&format!(
            "static const char** uf_fields_v[]={{{}}};\nstatic const int64_t* uf_offs_v[]={{{}}};\nstatic void uf_init_reflection(void){{ uf_st_n={}; uf_st_sids=uf_sids_v; uf_st_nf=uf_nf_v; uf_st_fields=uf_fields_v; uf_st_offs=uf_offs_v; }}\n",
            fnames.join(","),
            foffs.join(","),
            by_sid.len()
        ));
    } else {
        o.push_str("static void uf_init_reflection(void){}\n");
    }
    // string literals: GC-registered tag-9 str objects (pinned), so every
    // string in the language is a first-class str handle
    for (i, s) in p.strings.iter().enumerate() {
        let blen = s.len();
        o.push_str(&format!(
            "static struct {{ void* gc_next; void* gc_parent; uint64_t gc_flags; uint64_t tag; uint64_t len; uint64_t esz; uint64_t ety; uint64_t sz; uint64_t mlen; const char* mdata; char d[{}]; }} uf_sl{} = {{0,0,0,9,{},1,0,0,0,0,\"{}\"}};\n",
            blen + 1,
            i,
            blen,
            c_escape(s)
        ));
    }
    if !p.strings.is_empty() {
        o.push_str(&format!(
            "static void* uf_lits[] = {{{}}};\n",
            (0..p.strings.len()).map(|i| format!("(void*)&uf_sl{}", i)).collect::<Vec<_>>().join(",")
        ));
    }
    // extern globals (asm alias avoids clashing with libc declarations)
    for (i, name) in p.externs.iter().enumerate() {
        o.push_str(&format!("extern char uf_x{}[] __asm__(\"{}\");\n", i, name));
    }
    let ext_idx: HashMap<&str, usize> = p.externs.iter().enumerate().map(|(i, n)| (n.as_str(), i)).collect();
    // declarations for imported C functions (unprototyped: args are cast at the
    // call; asm alias avoids clashing with libc prototypes, e.g. printf)
    for (i, im) in p.imports.iter().enumerate() {
        o.push_str(&format!(
            "extern {} uf_im{}() __asm__(\"{}\");\n",
            c_type(&im.ret),
            i,
            im.name
        ));
    }
    // v14 variables: seqlocked shared vars (atomic cross-thread access)
    for v in &p.vars {
        o.push_str(&format!("static UFShVar var_{};\n", v));
    }
    // GC roots: all shared vars are precise roots (collector snapshots each)
    if !p.vars.is_empty() {
        o.push_str(&format!(
            "static UFShVar* uf_shvars[] = {{{}}};\n",
            p.vars.iter().map(|v| format!("&var_{}", v)).collect::<Vec<_>>().join(",")
        ));
    }
    // ---- debug metadata (--debug / -D) ----
    if opts.debug {
        // global variable names
        if !p.vars.is_empty() {
            o.push_str(&format!(
                "static const char* uf_vnames_v[] = {{{}}};\n",
                p.vars.iter().map(|v| format!("\"{}\"", v)).collect::<Vec<_>>().join(",")
            ));
        } else {
            o.push_str("static const char** uf_vnames_v = 0;\n");
        }
        // PC -> label name table (inverse of p.labels)
        let n_dbg = p.ins.len() + 1;
        o.push_str(&format!("static const char* uf_labnames_v[{}];\n", n_dbg));
        let mut pc_to_name: std::collections::HashMap<usize, &str> = std::collections::HashMap::new();
        for (name, pc) in labels_in_order(p) {
            pc_to_name.entry(pc).or_insert(name.as_str());
        }
        o.push_str("static void uf_init_labnames(void){");
        for (pc, name) in by_pc(&pc_to_name) {
            o.push_str(&format!("uf_labnames_v[{}]=\"{}\";", pc, name));
        }
        if !pc_to_name.contains_key(&0) {
            o.push_str("uf_labnames_v[0]=\"<entry>\";");
        }
        o.push_str("uf_labnames=uf_labnames_v;}\n");
        o.push_str(&format!("static long uf_labnames_n = {};\n", n_dbg));
        // local names per body: emit name arrays at file scope, then init function
        o.push_str(&format!("static const char** uf_ln_tab_v[{}];\nstatic long uf_ln_cnt_v[{}];\n", n_dbg, n_dbg));
        for (body_pc, names) in p.local_names() {
            if names.is_empty() { continue; }
            o.push_str(&format!(
                "static const char* uf_ln_b{}[]={{{}}};\n",
                body_pc,
                names.iter().map(|n| format!("\"{}\"", n)).collect::<Vec<_>>().join(",")
            ));
        }
        o.push_str("static void uf_init_local_names(void){");
        for (body_pc, names) in p.local_names() {
            if names.is_empty() { continue; }
            o.push_str(&format!("uf_ln_tab_v[{}]=uf_ln_b{};uf_ln_cnt_v[{}]={};", body_pc, body_pc, body_pc, names.len()));
        }
        o.push_str("uf_ln_tab=uf_ln_tab_v;uf_ln_cnt=uf_ln_cnt_v;}\n");
    }
    // v11: per-label local frame sizes. We emit a flat array indexed by
    // instruction PC (sparse, but simple and fast). uf_local_counts[pc] gives
    // the frame size for the call-entry label starting at pc.
    let n_ins = p.ins.len();
    o.push_str(&format!("static long uf_lc_v[{}];\n", n_ins + 1));
    if p.has_frames() {
        o.push_str("static void uf_init_locals(void){");
        for (pc, count) in p.frames() {
            o.push_str(&format!("uf_lc_v[{}]={};", pc, count));
        }
        o.push_str("}\n");
    } else {
        o.push_str("static void uf_init_locals(void){}\n");
    }
    o.push_str("static long uf_lc(long pc){ return (pc>=0&&(unsigned long)pc<(unsigned long)(sizeof(uf_lc_v)/sizeof(uf_lc_v[0])))?uf_lc_v[pc]:0; }\n");
    // ---- error-site table (always on): one entry per instruction holding
    // the innermost enclosing label and the instruction's source line.
    // die() and the dbg op format it; unknown sites (0 line) keep the
    // plain message.
    {
        // display names: the original (unmangled) label name — the table
        // reports what the user wrote
        let mut disp: std::collections::HashMap<usize, String> = std::collections::HashMap::new();
        for (n, pc) in labels_in_order(p) {
            disp.entry(pc)
                .or_insert_with(|| p.name_opt(pc).unwrap_or_else(|| n.clone()));
        }
        let mut labs: Vec<(usize, String)> = disp.into_iter().collect();
        labs.sort_by_key(|&(pc, _)| pc);
        let mut li = 0usize;
        let mut cur: Option<&String> = None;
        let mut entries = String::new();
        for i in 0..n_ins {
            while li < labs.len() && labs[li].0 <= i {
                cur = Some(&labs[li].1);
                li += 1;
            }
            let line = p.ins.get(i).map_or(0, |r| r.line);
            let file = p.ins.get(i).map_or(0, |r| r.file);
            let lab = match cur {
                Some(n) => format!("\"{}\"", n),
                None => "0".to_string(),
            };
            entries.push_str(&format!("{{{},{},(unsigned){}}},", lab, file, line));
        }
        o.push_str(&format!("static const UfSite uf_sites_v[] = {{{}}};\n", entries));
        if p.file_names.len() > 1 {
            o.push_str(&format!(
                "static const char* const uf_files_v[] = {{{}}};\n",
                p.file_names.iter().map(|f| format!("\"{}\"", f)).collect::<Vec<_>>().join(",")
            ));
        }
    }
    // ---- profiling/coverage label tables (--profile / --coverage) ----
    let n_labs;
    let prof_mode = opts.prof_mode();
    if prof_mode != 0 {
        let mut disp: std::collections::HashMap<usize, String> = std::collections::HashMap::new();
        for (n, pc) in labels_in_order(p) {
            disp.entry(pc)
                .or_insert_with(|| p.name_opt(pc).unwrap_or_else(|| n.clone()));
        }
        let mut labs: Vec<(usize, String)> = disp.into_iter().collect();
        labs.sort_by_key(|&(pc, _)| pc);
        n_labs = labs.len();
        o.push_str(&format!(
            "static const long uf_prof_lbls[] = {{{}}};\nstatic const char* const uf_prof_labs[] = {{{}}};\nstatic const unsigned uf_prof_lines[] = {{{}}};\n",
            labs.iter().map(|&(pc, _)| pc.to_string()).collect::<Vec<_>>().join(","),
            labs.iter().map(|lab| format!("\"{}\"", lab.1)).collect::<Vec<_>>().join(","),
            labs.iter().map(|&(pc, _)| p.line_of(pc).to_string()).collect::<Vec<_>>().join(",")
        ));
    } else {
        n_labs = 0;
    }
    // label -> instruction index
    let resolve = |name: &str| -> usize { resolve_in(p, name) };
    o.push_str("static void uf_rot1(Ctx*cx,long n){Cell t=cx->ds[cx->sp-1];for(long q=cx->sp-1;q>cx->sp-n;q--)cx->ds[q]=cx->ds[q-1];cx->ds[cx->sp-n]=t;}\n");
    o.push_str("static int uf_send_builtin(Ctx*cx,int64_t mid){switch(mid){");
    for (opname, sel, n) in crate::parse::MIGRATED {
        let h = crate::parse::fnv64(sel);
        let helper = match crate::parse::simple_ins(opname) {
            crate::ast::Ins::Simple(h) => h,
            _ => unreachable!("migrated ops are all simple"),
        };
        o.push_str(&format!("case {}LL:uf_rot1(cx,{});uf_cur_op=\"{}\";{}(cx);return 1;", h, n, sel, helper));
    }
    // v16.1 helper methods: dispatch-only selectors, prelude helpers
    for (sel, n, helper) in crate::parse::HELPER_METHODS {
        let h = crate::parse::fnv64(sel);
        o.push_str(&format!("case {}LL:uf_rot1(cx,{});uf_cur_op=\"{}\";{}(cx);return 1;", h, n, sel, helper));
    }
    o.push_str("default:if(uf_ext_send&&uf_ext_send(cx,mid))return 1;return 0;}}\n");

o.push_str("\nstatic void nk_run(Ctx*cx, long pc){\n  uf_current_ctx=cx;\n  if(pc<0){ goto *(void*)uf_entry_addr; }\n  /* v11: set up the entry label's local frame (v13: capacity-checked) */\n  cx->local_frames[cx->local_fsp++]=cx->local_base; cx->local_base+=uf_lc(pc); if(cx->local_base>cx->local_cap)die(\"local frame overflow\");\n");
    // v14: spawn frame lookup — body address -> frame size (spawned bodies
    // bind locals; the runtime bumps the callee frame like _call does).
    // Address-of-label constants only exist inside nk_run, so the tables
    // are static locals published through file-scope pointers on entry.
    {
        let mut lts = String::from("\nstatic const void* const _slt[] = {");
        let mut frs = String::from("\nstatic const long _sfr[] = {");
        let mut first = true;
        let mut lnames: Vec<(&String, &usize)> = p.labels.iter().collect();
        lnames.sort_by_key(|(_, &pc)| pc);
        let no_labels = lnames.is_empty();
        for (_name, &pc) in lnames {
            let f = p.frame_size(pc);
            if !first { lts.push(','); frs.push(','); }
            first = false;
            lts.push_str(&format!("&&{}", plab("", pc)));
            frs.push_str(&format!("{}", f));
        }
        if no_labels {
            lts = String::from("\nstatic const void* const _slt[] = {(void*)0};");
            frs = String::from("\nstatic const long _sfr[] = {0};");
        } else {
            lts.push_str(",(void*)0};");
            frs.push_str(",0};");
        }
        o.push_str(&format!("{}{}\n", lts, frs));
        o.push_str("uf_spawn_ltab=_slt;uf_spawn_frames=_sfr;\n");
    }
    // the uruk label table (see the declarations before the extension
    // fragments): built here because address-of-label constants only exist
    // inside nk_run, in the same form the spawn table and the method table
    // use. `uf_uruk_ltab` then serves every request through labels.c.
    if let Some(plan) = &p.uruk {
        if !plan.labels.is_empty() {
            let entries = plan
                .labels
                .iter()
                .map(|l| {
                    format!(
                        "{{\"{}\",&&L_{},{},\"{}\"}}",
                        l.name,
                        l.pc,
                        l.arity,
                        l.label.replace('\\', "\\\\").replace('"', "\\\"")
                    )
                })
                .collect::<Vec<_>>()
                .join(",");
            o.push_str(&format!(
                "  static const UrukLabelEntry uf_uruk_ltab_v[] = {{{}}};\n  uf_uruk_ltab=uf_uruk_ltab_v;uf_uruk_ltab_n={};\n",
                entries,
                plan.labels.len()
            ));
        }
    }

    if let Some(plan) = &p.uruk {
        if !plan.actions.is_empty() {
            for (i, action) in plan.actions.iter().enumerate() {
                let params = action.params.iter().map(|name| format!("\"{}\"", c_escape(name))).collect::<Vec<_>>().join(",");
                let types = action.param_types.iter().map(|ty| match ty {
                    Some(ty) => format!("\"{}\"", c_escape(ty)),
                    None => "0".to_string(),
                }).collect::<Vec<_>>().join(",");
                let fields = action.param_fields.iter().map(|field| match field {
                    Some(field) => format!("\"{}\"", c_escape(field)),
                    None => "0".to_string(),
                }).collect::<Vec<_>>().join(",");
                o.push_str(&format!("  static const char* uf_uruk_contract_params_{}[] = {{{}}};\n", i, if params.is_empty() { "0".to_string() } else { params }));
                o.push_str(&format!("  static const char* uf_uruk_contract_types_{}[] = {{{}}};\n", i, if types.is_empty() { "0".to_string() } else { types }));
                o.push_str(&format!("  static const char* uf_uruk_contract_fields_{}[] = {{{}}};\n", i, if fields.is_empty() { "0".to_string() } else { fields }));
                let writes = action.write_fields.iter().map(|field| format!("\"{}\"", c_escape(field))).collect::<Vec<_>>().join(",");
                o.push_str(&format!("  static const char* uf_uruk_contract_writes_{}[] = {{{}}};\n", i, if writes.is_empty() { "0".to_string() } else { writes }));
                let jobs = action.jobs.iter().map(|label| format!("\"{}\"", c_escape(label))).collect::<Vec<_>>().join(",");
                o.push_str(&format!("  static const char* uf_uruk_contract_jobs_{}[] = {{{}}};\n", i, if jobs.is_empty() { "0".to_string() } else { jobs }));
            }
            let entries = plan.actions.iter().enumerate().map(|(i, action)| {
                format!("{{\"{}\",{},uf_uruk_contract_params_{},uf_uruk_contract_types_{},uf_uruk_contract_fields_{},uf_uruk_contract_writes_{},{},uf_uruk_contract_jobs_{},{}}}",
                    c_escape(&action.name), action.param_types.len(), i, i, i, i, action.write_fields.len(), i, action.jobs.len())
            }).collect::<Vec<_>>().join(",");
            o.push_str(&format!("  static const UrukActionContract uf_uruk_contracts_v[] = {{{}}};\n  uf_uruk_contracts=uf_uruk_contracts_v;uf_uruk_contracts_n={};\n", entries, plan.actions.len()));
        }
        if !plan.contracts.is_empty() {
            let c_int = |v: i64| if v == i64::MIN { "INT64_MIN".to_string() } else { format!("{}LL", v) };
            for (i, contract) in plan.contracts.iter().enumerate() {
                let params = contract.params.iter().map(|ty| match ty {
                    Some(ty) => format!("\"{}\"", c_escape(ty)),
                    None => "0".to_string(),
                }).collect::<Vec<_>>().join(",");
                let result = contract.result.as_deref().map(|ty| format!("\"{}\"", c_escape(ty))).unwrap_or_else(|| "0".to_string());
                let required = contract.required.as_deref().map(|ty| format!("\"{}\"", c_escape(ty))).unwrap_or_else(|| "0".to_string());
                o.push_str(&format!("  static const char* uf_uruk_label_params_{}[] = {{{}}};\n", i, if params.is_empty() { "0".to_string() } else { params }));
                o.push_str(&format!("  static const UrukLabelContract uf_uruk_label_contract_{} = {{\"{}\",\"{}\",{},{},uf_uruk_label_params_{},{},{},{},{},{},{},{}}};\n",
                    i, c_escape(&contract.label), c_escape(&contract.name), contract.arity, contract.params.len(), i, result, required,
                    contract.min.is_some() as u8, contract.min.map(c_int).unwrap_or_else(|| "0".to_string()),
                    contract.max.is_some() as u8, contract.max.map(c_int).unwrap_or_else(|| "0".to_string()), contract.bounded as u8));
            }
            let entries = (0..plan.contracts.len()).map(|i| format!("&uf_uruk_label_contract_{}", i)).collect::<Vec<_>>().join(",");
            o.push_str(&format!("  static const UrukLabelContract* uf_uruk_label_contracts_v[] = {{{}}};\n  uf_uruk_label_contracts=uf_uruk_label_contracts_v;uf_uruk_label_contracts_n={};\n", entries, plan.contracts.len()));
        }
    }

    let n = p.ins.len();
    // Only labels that can be entered dynamically (initial pc, FOR bodies via
    // PushAddr, weave task entries, SEND methods, exports) go into labtab.
    // Every other label is reached exclusively by direct gotos, so leaving it
    // out of any address-taken context lets cc -O2 optimize across the static
    // control flow (loops, conditionals) instead of treating each label as an
    // irreducible indirect-branch target.
    let mut dyn_idx: std::collections::BTreeSet<usize> = std::collections::BTreeSet::new();
    dyn_idx.insert(0);
    for ins in p.ops() {
        match ins {
            Ins::PushAddr(l) => {
                dyn_idx.insert(resolve(l));
            }
            Ins::Weave(tasks) => {
                for t in tasks {
                    dyn_idx.insert(t.pc);
                }
            }
            _ => {}
        }
    }
    for (_, _, l) in &p.methods {
        dyn_idx.insert(resolve(l));
    }
    for (_, l) in &p.exports {
        dyn_idx.insert(resolve(l));
    }
    // Add init-TU entry points to dyn_idx so their labels are in labtab
    for &ipc in &p.init_pcs {
        dyn_idx.insert(ipc);
    }
    o.push_str("  static const void* labtab[] = {");
    for &i in &dyn_idx {
        o.push_str(&format!("[{}]=&&L_{},", i, i));
    }
    if dyn_idx.is_empty() {
        o.push_str("[0]=&&L_0,");
    }
    o.push_str("};\n");
    // init-TU spawns: each init.nd entry point gets a detached pthread,
    // spawned exactly once when main_cx enters at pc 0. We run this before
    // the labtab dispatch so it executes on the initial call with pc=0.
    if !p.init_pcs.is_empty() {
        o.push_str("  if(pc==0 && cx==main_cx) {");
        for &ipc in &p.init_pcs {
            o.push_str(&format!(
                "{{ uf_gc_worker_enter(); pthread_t th; if(pthread_create(&th,0,uf_init_worker,(void*)&&L_{})) die(\"init thread\"); pthread_detach(th); }}",
                ipc
            ));
        }
        o.push_str("  }\n");
    }
    // ENTRY: if the program has an entry label, pc 0 jumps to it (replaces jmp main)
    if let Some(el) = &p.entry_label {
        let eidx = resolve(el);
        o.push_str(&format!("  if(pc==0) goto L_{};\n", eidx));
    }
    o.push_str("  goto *labtab[pc];\n");
    // method dispatch table (SEND): (type key, selector hash, arity, name,
    // code address). Arity comes from the method label's declared params —
    // the receiver is the first parameter.
    o.push_str("  static const struct { int64_t tk; int64_t mh; int64_t ar; const char* nm; const void* lab; } uf_mt[] = {");
    if p.methods.is_empty() {
        o.push_str("{0,0,1,0,&&L_0}");
    } else {
        for (tk, mh, l) in &p.methods {
            let pc = resolve(l);
            let ar = p.param_count(pc).max(1);
            let nm = l.rsplit('.').next().unwrap_or(l);
            o.push_str(&format!("{{{},{}LL,{},\"{}\",&&L_{}}},", tk, mh, ar, nm, pc));
        }
    }
    o.push_str("};\n");
    // v16 built-in methods: the fallback dispatch for migrated ops. Each
    // case rotates the send window (receiver on top -> receiver first, the
    // helper's push order) and calls the same helper the direct opcode
    // path uses. User @Type entries with the same selector key take
    // precedence (the table scan runs first).
        // Dispatch emission: basic-block stack virtualization (see emit_range
    // above) — jump targets start basic blocks.
    let targets: std::collections::HashSet<usize> = p.labels.values().copied().collect();
    // FOR inlining: a For immediately preceded by PushAddr of a compile-time
    // known label, whose body is structurally inlinable (no early RET, no
    // internal jump leaving the body range), is emitted as a direct C loop
    // over a renamed inline copy of the body (emit_range, recursively for
    // nested FORs). The PushAddr feeding it is elided. Any other FOR
    // (computed address, weird layout, deep recursion) keeps the subroutine
    // path.
    let mut inline_fors: HashMap<usize, (usize, usize)> = HashMap::new();
    let mut inline_ffolds: HashMap<usize, (usize, usize)> = HashMap::new();
    let mut inline_whiles: HashMap<usize, (usize, usize, usize, usize)> = HashMap::new();
    let mut inline_ifs: HashMap<usize, (usize, usize, usize, usize)> = HashMap::new();
    let mut suppress: std::collections::HashSet<usize> = std::collections::HashSet::new();
    for j in 1..p.ins.len() {
        if let (Ins::PushAddr(l), Ins::For) = (&p.ins[j - 1].op, &p.ins[j].op) {
            if targets.contains(&(j - 1)) {
                continue; // control can jump onto the PushAddr; keep it
            }
            let bs = resolve(l);
            if let Some(be) = for_body_range(&p.ins, bs) {
                if inlinable_for(p, bs, be) {
                    inline_fors.insert(j, (bs, be));
                    suppress.insert(j - 1);
                }
            }
        }
        // FFOLD inlining: detect PushAddr(label), Simple("op_ffold")
        if let (Ins::PushAddr(l), Ins::Simple(h)) = (&p.ins[j - 1].op, &p.ins[j].op) {
            if *h == "op_ffold" && !targets.contains(&(j - 1)) {
                let bs = resolve(l);
                if let Some(be) = for_body_range(&p.ins, bs) {
                    if inlinable_for(p, bs, be) {
                        inline_ffolds.insert(j, (bs, be));
                        suppress.insert(j - 1);
                    }
                }
            }
            // FSPLIT inlining: same pattern as FFOLD
            if *h == "op_fsplit" && !targets.contains(&(j - 1)) {
                let bs = resolve(l);
                if let Some(be) = for_body_range(&p.ins, bs) {
                    if inlinable_for(p, bs, be) {
                        inline_ffolds.insert(j, (bs, be)); // reuse the same map
                        suppress.insert(j - 1);
                    }
                }
            }
            // RANGEFOLD inlining: same pattern as FFOLD
            if *h == "op_rangefold" && !targets.contains(&(j - 1)) {
                let bs = resolve(l);
                if let Some(be) = for_body_range(&p.ins, bs) {
                    if inlinable_for(p, bs, be) {
                        inline_ffolds.insert(j, (bs, be));
                        suppress.insert(j - 1);
                    }
                }
            }
        }
        // CALL inlining was removed in v13: every call now goes through the
        // standard cs mechanism so the callee's RET can drain the data stack
        // back to the caller's saved pointer.
        // IR order: PushAddr(cond_label) at j-2, PushAddr(body_label) at j-1
        if j >= 2 {
            if let (Ins::PushAddr(cl), Ins::PushAddr(bl), Ins::While) = (&p.ins[j - 2].op, &p.ins[j - 1].op, &p.ins[j].op) {
                if !targets.contains(&(j - 2)) && !targets.contains(&(j - 1)) {
                    let bbs = resolve(bl);
                    let cbs = resolve(cl);
                    if let (Some(bbe), Some(cbe)) = (for_body_range(&p.ins, bbs), for_body_range(&p.ins, cbs)) {
                        if inlinable_for(p, bbs, bbe) && inlinable_for(p, cbs, cbe) {
                            inline_whiles.insert(j, (bbs, bbe, cbs, cbe));
                            suppress.insert(j - 2);
                            suppress.insert(j - 1);
                        }
                    }
                }
            }
            if let (Ins::PushAddr(tl), Ins::PushAddr(el), Ins::IfElse) = (&p.ins[j - 2].op, &p.ins[j - 1].op, &p.ins[j].op) {
                // a fn cell at j-3 is the COND (v16.1 polymorphic conds) —
                // the inline path tests the vstack value only, so route fn
                // conds to the generic emitter (which calls them)
                let fn_cond = j >= 3 && matches!(p.ins[j - 3].op, Ins::PushAddr(_));
                if !fn_cond && !targets.contains(&(j - 2)) && !targets.contains(&(j - 1)) {
                    let tbs = resolve(tl);
                    let ebs = resolve(el);
                    if let (Some(tbe), Some(ebe)) = (for_body_range(&p.ins, tbs), for_body_range(&p.ins, ebs)) {
                        if inlinable_for(p, tbs, tbe) && inlinable_for(p, ebs, ebe) {
                            inline_ifs.insert(j, (tbs, tbe, ebs, ebe));
                            suppress.insert(j - 2);
                            suppress.insert(j - 1);
                        }
                    }
                }
            }
        }
        if j >= 1 {
            if let (Ins::PushAddr(l), Ins::If) = (&p.ins[j - 1].op, &p.ins[j].op) {
                // a fn cell at j-2 is the COND (v16.1 polymorphic conds) —
                // inline only value conds
                let fn_cond = j >= 2 && matches!(p.ins[j - 2].op, Ins::PushAddr(_));
                if !fn_cond && !targets.contains(&(j - 1)) && !trivial_loop_exit(p, l) {
                    let tbs = resolve(l);
                    if let Some(tbe) = for_body_range(&p.ins, tbs) {
                        if inlinable_for(p, tbs, tbe) {
                            // usize::MAX else range = no else branch
                            inline_ifs.insert(j, (tbs, tbe, usize::MAX, usize::MAX));
                            suppress.insert(j - 1);
                        }
                    }
                }
            }
        }
    }
    // Compute types and body mapping BEFORE outlined-body detection so we
    // can find the full extent of each call body (including continuation labels).
    let (local_types, numeric_slots, shared_types) = compute_local_types(p);

    // Outlined call bodies: detect call bodies that use locals and contain
    // while loops but don't call other uf bodies (only externs). These are
    // emitted as separate C functions so GCC's register allocator handles
    // the hot inner loops without being overwhelmed by the monolithic
    // dispatch function's register pressure.
    let mut outlined_bodies: HashMap<usize, (usize, usize)> = HashMap::new(); // call_pc -> (body_start, body_end)
    for j in 1..p.ins.len() {
        if let Ins::Call(l) = &p.ins[j].op {
            let bs = resolve(l);
            // Find the full body extent using the stored body ids: all instructions k
            // where p.ins[k].body == bs form the body (including continuation
            // labels like while-cond/while-body that belong to this body).
            let be = {
                let mut end = bs + 1;
                while end < p.ins.len() && p.ins[end].body == bs { end += 1; }
                end
            };
            // Must use locals
            let has_locals = (bs..be).any(|k| matches!(p.ins[k].op, Ins::LocalSetI(_) | Ins::LocalGetI(_)));
            if !has_locals { continue; }
            // Must contain at least one while or inlined-for loop (the hot pattern)
            let has_loop = (bs..be).any(|k| {
                matches!(p.ins[k].op, Ins::While) ||
                (matches!(p.ins[k].op, Ins::For) && inline_fors.contains_key(&k))
            });
            if !has_loop { continue; }
            // Must not call other uf bodies (only externs/simple ops)
            let calls_others = (bs..be).any(|k| matches!(&p.ins[k].op, Ins::Call(_)));
            if calls_others { continue; }
            // Must not have unsuppressed PushAddr (inlined-while PushAddrs are
            // suppressed and fine — they never use the call-stack mechanism)
            let has_pushaddr = (bs..be).any(|k| matches!(&p.ins[k].op, Ins::PushAddr(_)) && !suppress.contains(&k));
            if has_pushaddr { continue; }
            // Outline EVERY call site of the label (not just the first): the
            // threaded `goto L_` fallback runs the loop inside the monolithic
            // nk_run where GCC's register allocator degrades, so any
            // additional call site must also go through the small function.
            outlined_bodies.insert(j, (bs, be));
        }
    }

    // v13.2: fused elementwise regions are NOT suppressed — the guarded block
    // jumps past them on success; on decline the original instructions run
    // (they are the fallback path). Emission happens in emit_range.
    // the program-wide emission context (see Emitter)
    let em = Emitter {
        p,
        targets: &targets,
        inline_fors: &inline_fors,
        inline_ffolds: &inline_ffolds,
        inline_whiles: &inline_whiles,
        inline_ifs: &inline_ifs,
        outlined_bodies: &outlined_bodies,
        suppress: &suppress,
        ext_idx: &ext_idx,
        numeric: &numeric_slots,
        shared_types: &shared_types,
        local_types: &local_types,
        opts: *opts,
        discard_ret: Some(&discard_ret),
        gpu,
    };
    // Emit outlined body functions BEFORE nk_run (one per body_start, even
    // if multiple call sites share it)
    let mut outlined_fns = String::new();
    let mut outlined_emitted: std::collections::HashSet<usize> = std::collections::HashSet::new(); // body_starts already emitted
    // one function per body, in body order (the map is hash-ordered)
    let mut outlined_order: Vec<(usize, usize)> = outlined_bodies.values().copied().collect();
    outlined_order.sort_unstable();
    for &(bs, be) in &outlined_order {
        if outlined_emitted.contains(&bs) { continue; }
        outlined_emitted.insert(bs);
        let fname = format!("uf_ob_{}", bs);
        let oarity = p.param_count(bs);
        // v14: fb = the caller's live-slot count, passed by the call site —
        // the frame is pushed past the caller's slots (no callee overlap)
        outlined_fns.push_str(&format!(
            "static void {}(Ctx*cx,long fb){{cx->local_frames[cx->local_fsp++]=cx->local_base;cx->local_base+=fb;\n",
            fname
        ));
        // v13: the outline's own pre-arg data-stack pointer — its RET drains
        // back to it and pushes the return value
        outlined_fns.push_str(&format!("long _osp=cx->sp>{}?cx->sp-{}:0;\n", oarity, oarity));
        let ob_prefix = format!("OB{}_", bs);
        // Emit the body code — use empty reg/arr_ptr maps; the inlined while
        // loops within the body will do their own register caching.
        emit_range(&mut outlined_fns, &em, &Scope { start: bs, end: be, prefix: &ob_prefix, depth: 0, reg: &HashMap::new(), arr_ptr: &HashMap::new(), shared_hoist: &HashMap::new(), suppress_flush: false });
        // If the body has no explicit RET at the end (shouldn't happen, but
        // be safe), restore the frame.
        outlined_fns.push_str(&format!("cx->local_base=cx->local_frames[--cx->local_fsp];{}}}\n", if opts.debug { "cx->call_csp--;" } else { "" }));
    }
    // Insert outlined functions after uf_lc but before nk_run's body
    if !outlined_fns.is_empty() {
        // Find the nk_run function definition (not the forward declaration).
        // The forward declaration is "static void nk_run(Ctx*cx, long pc);"
        // while the definition is "static void nk_run(Ctx*cx, long pc){".
        let search = "static void nk_run(Ctx*cx, long pc){";
        let insert_pos = o.find(search).unwrap_or_else(|| {
            // Fallback: find the last occurrence of nk_run
            o.rfind("static void nk_run").unwrap_or(o.len())
        });
        o.insert_str(insert_pos, &outlined_fns);
    }
    emit_range(&mut o, &em, &Scope { start: 0, end: n, prefix: "", depth: 0, reg: &HashMap::new(), arr_ptr: &HashMap::new(), shared_hoist: &HashMap::new(), suppress_flush: false });
    o.push_str(&format!("L_{}: return;\n}}\n", n));

    // exported wrappers (fixed 4-arg C ABI trampoline, run on the main ctx)
    for (cname, label) in &p.exports {
        let lidx = resolve(label);
        o.push_str(&format!(
            "uint64_t {}(uint64_t a0,uint64_t a1,uint64_t a2,uint64_t a3){{Ctx*cx=main_cx;long base=cx->sp;long _lb=cx->local_base;pushp(cx,(void*)a0);pushp(cx,(void*)a1);pushp(cx,(void*)a2);pushp(cx,(void*)a3);nk_run(cx,{});uint64_t r=(cx->sp>base)?(uint64_t)pop(cx).i:0;cx->sp=base;cx->local_base=_lb;return r;}}\n",
            cname, lidx
        ));
    }
    let lits_arg = if p.strings.is_empty() { "0,0".to_string() } else { format!("uf_lits,{}", p.strings.len()) };
    let roots_arg = if p.vars.is_empty() { "0,0".to_string() } else { format!("uf_shvars,{}", p.vars.len()) };
    let dbg_init = if opts.debug {
        "uf_debug_mode=1;uf_vnames=uf_vnames_v;uf_init_labnames();uf_init_local_names();"
    } else { "" };
    let sites_init = format!(
        "uf_sites=uf_sites_v;uf_nsites={};{}",
        n_ins,
        if p.file_names.len() > 1 {
            format!("uf_files=uf_files_v;uf_nfiles={};", p.file_names.len())
        } else {
            String::new()
        }
    );
    let prof_init = if prof_mode != 0 {
        format!("uf_prof_init({},{});", n_ins, prof_mode)
    } else { String::new() };
    let prof_end = if prof_mode != 0 {
        format!("uf_prof_report(uf_prof_lbls,uf_prof_labs,uf_prof_lines,{});", n_labs)
    } else { String::new() };
    o.push_str(&format!("int main(int argc,char**argv){{nk_argc=argc;nk_argv=(void*)argv;{}uf_init_reflection();uf_init_locals();{}{}uf_init_lits({});uf_gc_setshared({});{}uf_gc_init();nk_run(main_cx,0);{}return 0;}}\n", sites_init, dbg_init, prof_init, lits_arg, roots_arg, runtime_cfg, prof_end));
    o
}

pub fn gen_call_ext(im: &Import, sym: &str) -> String {
    let vararg = im.params.iter().any(|t| t == "...");
    let fixed: Vec<&String> = im.params.iter().filter(|t| *t != "...").collect();
    let mut o = String::from("{");
    if vararg {
        // printf-style variadic convention: the call site pushes
        // [fixed params..., varargs..., arg-count] — the count is the
        // topmost cell, so no stack scanning is needed (a scan can be
        // hijacked by unrelated pointer cells left deeper on the stack).
        o.push_str("int c=(int)uf_i(pop(cx));if(c<0||c>8)die(\"variadic call: top cell must be the vararg count (0-8); got a value outside that range — the call site is missing the count cell\");Cell ex[8];for(int k=c-1;k>=0;k--){ex[k]=pop(cx);if(ex[k].tag==2&&ex[k].i&&uf_is_str(ex[k]))ex[k].i=(int64_t)uf_sptr(ex[k]);}");
        for (k, _) in fixed.iter().enumerate().rev() {
            o.push_str(&format!("Cell a{}=pop(cx);", k));
        }
        if im.ret == "void" {
            o.push_str("switch(c){");
        } else {
            o.push_str(&format!("{} r;switch(c){{", c_retty(&im.ret)));
        }
        let fty: Vec<&str> = fixed.iter().map(|t| c_type(t)).collect();
        for c in 0..=8 {
            let casts: Vec<String> = fixed
                .iter()
                .enumerate()
                .map(|(k, t)| arg_cast(c_type(t), &format!("a{}", k)))
                .collect();
            let mut callargs = casts;
            for k in 0..c {
                callargs.push(format!("ex[{}].i", k));
            }
            let dots = if c > 0 { ",..." } else { "" };
            o.push_str(&format!(
                "case {}: {}(({}(*)({}{})){})({});break;",
                c,
                if im.ret == "void" { "" } else { "r=" },
                c_retty(&im.ret),
                fty.join(","),
                dots,
                sym,
                callargs.join(",")
            ));
        }
        o.push_str("default: die(\"vararg: too many args\");}");
        if im.ret != "void" {
            o.push_str(&ret_push(&im.ret, "r"));
        }
        o.push_str("}\n");
        return o;
    }
    for (k, _) in fixed.iter().enumerate().rev() {
        o.push_str(&format!("Cell a{}=pop(cx);", k));
    }
    let fty: Vec<&str> = fixed.iter().map(|t| c_type(t)).collect();
    let casts: Vec<String> = fixed
        .iter()
        .enumerate()
        .map(|(k, t)| arg_cast(c_type(t), &format!("a{}", k)))
        .collect();
    if im.ret == "void" {
        o.push_str(&format!(
            "((void(*)({})){})({});",
            fty.join(","),
            sym,
            casts.join(",")
        ));
    } else {
        o.push_str(&format!(
            "{} r=(({}(*)({})){})({});",
            c_retty(&im.ret),
            c_retty(&im.ret),
            fty.join(","),
            sym,
            casts.join(",")
        ));
        o.push_str(&ret_push(&im.ret, "r"));
    }
    o.push_str("}\n");
    o
}

pub fn arg_cast(ct: &str, var: &str) -> String {
    match ct {
        "int64_t" => format!("(int64_t)({0}.tag==T_FLOAT?(int64_t)uf_f({0}):{0}.i)", var),
        "double" => format!("uf_f({})", var),
        "void*" => format!("(void*)uf_sptr({})", var),
        "char" => format!("(char){}.i", var),
        "_Bool" => format!("(_Bool)uf_truthy({})", var),
        _ => var.to_string(),
    }
}

pub fn ret_push(ret: &str, var: &str) -> String {
    match ret {
        "int" => format!("pushi(cx,(int64_t){});", var),
        "float" => format!("pushf(cx,{});", var),
        "ptr" | "handle" => format!("pushp(cx,{});", var),
        "byte" => format!("pushi(cx,(int64_t){});", var),
        "bool" => format!("pushc(cx,uf_mkb({}));", var),
        _ => String::new(),
    }
}

// ---------------- driver ----------------

#[cfg(test)]
mod tests {
    use super::*;
    use crate::lex::lex_source;
    use crate::parse::parse;
    use crate::sandbox::Caps;

    // codegen only: the returned C text must carry the runtime entry points;
    // nothing here invokes cc
    #[test]
    fn gen_emits_main_run_and_entry_label() {
        let src = "entry:\n  \"hello\" print\n  ret\n";
        let mut structs = StructMap::new();
        let caps = Caps::unrestricted();
        let tu = parse(lex_source(src), &mut structs, &caps);
        let p = crate::front::compile_one(tu, &mut structs);
        let c = gen(&p, &structs, &GenOptions::default(), &GpuPlan::default(), "", "");
        assert!(c.contains("int main("), "generated C must define main");
        assert!(c.contains("nk_run(main_cx,0)"), "main must enter through nk_run");
        assert!(c.contains("&&L_0"), "the entry label's dispatch target is missing");
        assert!(c.contains("\"entry\""), "the entry label name must reach the error-site table");
    }

    // The uruk label table (front/uruk.rs): a plan emits one
    // name→(address, arity) entry per label — inside nk_run, in the
    // computed-goto form the spawn and method tables use — and no plan
    // emits nothing at all (the emitted-C oracle depends on that).
    #[test]
    fn uruk_label_table_emission() {
        let src = "0 n!\n1 'bump consume\nret\nbump: k!\n  ret k print\n";
        let mut structs = StructMap::new();
        let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
        let mut p = crate::front::compile_one(tu, &mut structs);
        let plain = gen(&p, &structs, &GenOptions::default(), &GpuPlan::default(), "", "");
        assert!(!plain.contains("uf_uruk_ltab"), "no plan, no table");
        let bump = p.labels["main:bump"];
        p.uruk = Some(UrukPlan {
            labels: vec![
                UrukLabelEntry { name: "n".into(), label: "main:n".into(), pc: 0, arity: 0 },
                UrukLabelEntry { name: "bump".into(), label: "main:bump".into(), pc: bump, arity: 1 },
            ],
            ..Default::default()
        });
        let with = gen(&p, &structs, &GenOptions::default(), &GpuPlan::default(), "", "");
        assert!(with.contains("typedef struct { const char* name; const void* addr; long arity; const char* label; } UrukLabelEntry;"), "{}", &with[..400]);
        let want = format!("static const UrukLabelEntry uf_uruk_ltab_v[] = {{{{\"n\",&&L_0,0,\"main:n\"}},{{\"bump\",&&L_{},1,\"main:bump\"}}}};", bump);
        let got = with.lines().find(|l| l.contains("uf_uruk_ltab_v[]")).unwrap_or("<no table>");
        assert_eq!(got.trim(), want, "the table entries");
        assert!(with.contains("uf_uruk_ltab=uf_uruk_ltab_v;uf_uruk_ltab_n=2;"));
        // the table sits inside nk_run, after the spawn table publish
        let at = with.find("uf_uruk_ltab=uf_uruk_ltab_v").unwrap();
        let nk = with.find("static void nk_run(Ctx*cx, long pc){").unwrap();
        let body = with.find("  goto *labtab[pc];").unwrap();
        assert!(nk < at && at < body, "the publish statement must be inside nk_run's prologue");
    }

    fn c_of(src: &str, opts: &GenOptions) -> String {
        let mut structs = StructMap::new();
        let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
        let p = crate::front::compile_one(tu, &mut structs);
        gen(&p, &structs, opts, &GpuPlan::default(), "", "")
    }

    const A: &str = "3 4 add print\nret\nsq: x!\n  ret x x mul\n";
    const B: &str = "5 0 loop_body while\nret\nloop_body: n!\n  n print\n  ret n 1 sub\n";

    // gen is a function of its arguments: no process-global state, so two
    // programs compiled in one process (in either order) cannot cross-talk
    // and the same program always yields the same text.
    #[test]
    fn gen_is_reentrant_and_repeatable() {
        let (ab, ba) = (c_of(A, &GenOptions::default()), c_of(B, &GenOptions::default()));
        let (ba2, ab2) = (c_of(B, &GenOptions::default()), c_of(A, &GenOptions::default()));
        assert_eq!(ab, ab2, "A's output depended on what was compiled before it");
        assert_eq!(ba, ba2, "B's output depended on what was compiled before it");
        assert_ne!(ab, ba);
    }

    // Options are values too: each switch shows up in `main`, and nothing
    // leaks between calls with different options. (Markers are checked inside
    // `main` — the prelude defines uf_prof_init/uf_prof_report unconditionally.)
    #[test]
    fn gen_options_are_per_call() {
        let main_of = |src: &str, opts: &GenOptions| {
            let c = c_of(src, opts);
            c[c.find("int main(").unwrap()..].to_string()
        };
        let plain = main_of(A, &GenOptions::default());
        assert!(!plain.contains("uf_debug_mode=1;") && !plain.contains("uf_prof_init("));
        let dbg = main_of(A, &GenOptions { debug: true, ..GenOptions::default() });
        assert!(dbg.contains("uf_debug_mode=1;"), "--debug must bake the crash-dump mode");
        let prof = main_of(A, &GenOptions { profile: true, ..GenOptions::default() });
        assert!(prof.contains("uf_prof_init(") && !prof.contains("uf_debug_mode=1;"));
        assert!(prof.contains("uf_prof_report("));
        let cov = main_of(A, &GenOptions { coverage: true, ..GenOptions::default() });
        assert!(cov.contains("uf_prof_report("));
        assert_ne!(prof, cov, "profile and coverage bake different modes");
        assert_eq!(main_of(A, &GenOptions::default()), plain, "an optioned call changed a later plain call");
        assert_eq!(GenOptions::default().prof_mode(), 0);
        assert_eq!(GenOptions { profile: true, ..GenOptions::default() }.prof_mode(), 1);
        assert_eq!(GenOptions { coverage: true, ..GenOptions::default() }.prof_mode(), 2);
    }

    // An empty compute plan emits no fused dispatch; a plan with a task
    // kernel emits one exactly at that task's entry.
    #[test]
    fn gpu_plan_tasks_reach_the_emitter() {
        let mut structs = StructMap::new();
        let src = "weave\n  a:\n    ret 1\n  b: a!\n    ret a 2 add\nrun\n";
        let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
        let p = crate::front::compile_one(tu, &mut structs);
        let (a_pc, b_pc) = match p.ops().find(|i| matches!(i, Ins::Weave(_))) {
            Some(Ins::Weave(ts)) => (ts[0].pc, ts[1].pc),
            _ => panic!("the fixture is a two-task weave"),
        };
        let opts = GenOptions::default();
        let none = gen(&p, &structs, &opts, &GpuPlan::default(), "", "");
        assert!(none.contains("static Cell uf_gpu_task("), "sanity: the prelude defines the launcher");
        assert!(!none.contains("uf_gpu_task(cx,"));
        let kernel = crate::compute::TaskKernel {
            pc: a_pc,
            ninputs: 0,
            expr: crate::compute::TExpr::Const(1.0),
            name: "t_a".to_string(),
            glsl: String::new(),
        };
        let plan = GpuPlan { tasks: vec![kernel], regions: Vec::new() };
        assert_eq!(plan.task_kernel_at(a_pc), Some((crate::compute::static_kernel_count(), 0)));
        assert_eq!(plan.task_kernel_at(b_pc), None);
        let some = gen(&p, &structs, &opts, &plan, "", "");
        assert_eq!(some.matches("uf_gpu_task(cx,").count(), 1, "one dispatch, at task a's entry");
    }

}
