//! The strictness pass (`strict` / `loose`, v14.1): an abstract
//! interpretation over a static stack model that rejects implicit coercion
//! of strict values, then erases the markers.

use crate::ast::*;
use crate::front::scope::index;
use crate::parse::helper_effect;
use crate::diag::Diagnostic;
use crate::user_diag;
use std::collections::{HashMap, HashSet};

// ---------------- strictness: strict / loose (v14.1) ----------------
//
// `strict` (🔒, v → v) marks the value on the hidden stack: from then on the
// value may not be implicitly coerced — any op that performs implicit
// universal coercion (numeric/string context, truthiness, element coercion)
// on it is a compile error. Strictness is a property of the VALUE, tracked
// entirely at compile time: it follows the value through copies and
// assignments, and any op that consumes a strict value makes every variable
// that supplied a value operand to that op strict, and the op's outputs
// strict (contagion). `loose` (🔓, v → v) removes the property; contagion
// overrides prior looseness — only an explicit `loose` clears it.
//
// The pass is an abstract interpretation over a static stack model close to
// the arity checker's (helper_effect + poisoning), except that a body's
// incoming cells are still seeded from the positional arity heuristic
// (`arity_at` below) rather than invoke-site entry depths
// (`label_entry_depths`) — continuation caller cells are not seeded. Opaque
// regions (syscalls, FFI, statically unknown stack shapes) poison the taint:
// no error, no propagation there — the same conservative fallback as arity.
// Weave scheduling is the one boundary the pass does follow (Nmerkar-Uruk
// "Task boundaries"): task bodies are seeded with their declared input cells
// and a producer whose ret is strict taints the receiving task's params,
// fanout elements included, before the markers are erased.

// Ops whose runtime semantics perform implicit universal coercion on a value
// operand. Keyed by the C helper name (Ins::Simple payload).
pub(crate) fn is_coercing(h: &str) -> bool {
    crate::ops::by_helper(h).map_or(false, |d| d.coercing)
}

// Ops that invoke a quoted label with operand-derived values: a strict value
// operand taints the quoted label's parameters (elements of a strict
// collection are strict).
pub(crate) fn is_callback_op(h: &str) -> bool {
    crate::ops::by_helper(h).map_or(false, |d| d.callback_op)
}

// FMT (37): args… fmt → h. The op has no fixed registry effect — its pop
// count is 1 + the number of directives in the format string, which the
// runtimes count at runtime (`uf_count` in the C prelude, `fmtCount` in the
// JS runtime; the count, not the engine, decides the pops). When the fmt
// operand is a string literal the count is static, so this pass recovers
// the site's real shape and a strict argument (or format string) is
// rejected as the SPEC's string context requires. The directive rule
// mirrors both runtimes exactly: `%%` is a literal percent; the flags
// `-+ #0` are skipped; every other directive pops one arg, plus one more
// for a `*` width.
fn fmt_directives(f: &str) -> i64 {
    let b = f.as_bytes();
    let (mut c, mut i) = (0i64, 0usize);
    while i < b.len() {
        if b[i] == b'%' {
            if i + 1 < b.len() && b[i + 1] == b'%' {
                i += 2;
                continue;
            }
            let mut q = i + 1;
            while q < b.len() && matches!(b[q], b'-' | b'+' | b' ' | b'#' | b'0') {
                q += 1;
            }
            c += 1;
            if q < b.len() && b[q] == b'*' {
                c += 1;
            }
        }
        i += 1;
    }
    c
}

// The fmt site's static effect: `Some((1 + directives, 1))` when the operand
// immediately below the op is a string literal (compile-time markers may
// sit between), `None` — poison, exactly as before — for any other producer
// (a variable, a call result, …).
pub(crate) fn fmt_site_effect(p: &Program, i: usize) -> Option<(i64, i64)> {
    let mut j = i;
    while j > 0 {
        j -= 1;
        match &p.ins[j].op {
            Ins::PushS(k) => return Some((1 + fmt_directives(&p.strings[*k]), 1)),
            Ins::Strict | Ins::Loose => continue,
            _ => return None,
        }
    }
    None
}

// mnemonic for an error message
fn strict_op_mnem(h: &str) -> String {
    match h {
        "op_add" => "add".to_string(), "op_sub" => "sub".to_string(), "op_mul" => "mul".to_string(), "op_div" => "div".to_string(),
        "op_rem" => "rem".to_string(), "op_pow" => "pow".to_string(), "op_sqrt" => "sqrt".to_string(), "op_inc" => "inc".to_string(),
        "op_dec" => "dec".to_string(), "op_lt" => "lt".to_string(), "op_gt" => "gt".to_string(), "op_lte" => "lte".to_string(),
        "op_gte" => "gte".to_string(), "op_eq" => "eq".to_string(),
        "op_cat" => "concat".to_string(), "op_join" => "join".to_string(), "op_split" => "split".to_string(),
        "op_fmt" => "format".to_string(), "op_find" => "find".to_string(), "op_repl" => "replace_all".to_string(),
        "op_replace" => "regex_replace".to_string(), "op_rsplit" => "regex_split".to_string(),
        "op_trim" => "trim".to_string(), "op_up" => "uppercase".to_string(), "op_down" => "lowercase".to_string(),
        "op_starts" => "starts_with".to_string(), "op_ends" => "ends_with".to_string(), "op_slice" => "slice".to_string(),
        "op_glob" => "glob_match".to_string(), "op_match" => "regex_match".to_string(), "op_walk" => "walk".to_string(),
        "op_not" => "not".to_string(), "op_orelse" => "orelse".to_string(),
        "op_veq" => "scalar_eq".to_string(), "op_vlt" => "scalar_lt".to_string(), "op_vgt" => "scalar_gt".to_string(),
        "op_vge" => "scalar_gte".to_string(), "op_vle" => "scalar_lte".to_string(),
        "op_vand" => "bitmap_and".to_string(), "op_vor" => "bitmap_or".to_string(), "op_vnot" => "bitmap_not".to_string(),
        "op_vcount" => "bitmap_count".to_string(), "op_vgather" => "array_gather".to_string(),
        "op_vsum" => "sum".to_string(), "op_vmean" => "mean".to_string(), "op_vmin" => "min".to_string(), "op_vmax" => "max".to_string(),
        "op_vemax" => "array_max".to_string(), "op_vemin" => "array_min".to_string(),
        "op_vargsort" => "array_argsort".to_string(), "op_vsearchsorted" => "array_search_sorted".to_string(),
        "op_vwhere" => "array_where".to_string(), "op_vmap" => "array_map".to_string(), "op_vfold" => "array_reduce".to_string(),
        "op_arr" => "array".to_string(), "op_tensor" => "tensor".to_string(),
        "op_addto" => "add_to".to_string(), "op_faddto" => "field_add_to".to_string(), "op_finc" => "field_inc".to_string(),
        other => other.strip_prefix("op_").unwrap_or(other).to_string(),
    }
}

#[derive(Clone)]
struct SEntry {
    strict: bool,
    addr: bool,        // code address (PushAddr): not a value, never tainted
    prov: Vec<String>, // taint keys of variables holding this value
}

/// The weave-edge provenance of a tainted value: var key → (producing task,
/// consuming task). A strict value that crossed a task boundary names both
/// labels in the diagnostic (Nmerkar-Uruk "Task boundaries": "The build
/// reports the producing and consuming labels").
type WeaveEdges = HashMap<String, (String, String)>;

fn strict_err(op: &str, what: &str, prov: &[String], line: u32, edges: &WeaveEdges) -> Diagnostic {
    let src = if prov.is_empty() {
        String::new()
    } else {
        let names: Vec<String> = prov
            .iter()
            .map(|k| format!("'{}'", k.rsplit(':').next().unwrap_or(k)))
            .collect();
        format!(" (value of variable {})", names.join(", "))
    };
    let edge = prov
        .iter()
        .find_map(|k| edges.get(k))
        .map(|(prod, cons)| format!(" — the value arrives from task '{}', an input of task '{}'", prod, cons))
        .unwrap_or_default();
    user_diag!(
        "parse",
        Some(line),
        "strict: {} cannot be implicitly coerced by `{}` — convert explicitly (parse_int/parse_float/format_int/format_float, structural_equal), or apply `loose` first{}{}",
        what, op, src, edge
    )
}

/// The callable immediately before a Uruk registration or submission.  The
/// scan is deliberately small: it recognizes a direct label and an `on`
/// target (`label pool on ... job`), but never guesses through an arbitrary
/// computation.  Saved-Weave tasks are collected separately from the IR.
fn uruk_label_before(p: &Program, i: usize) -> Option<usize> {
    let mut j = i;
    for _ in 0..6 {
        if j == 0 { break; }
        j -= 1;
        match &p.ins[j].op {
            Ins::PushAddr(label) => return p.labels.get(label).copied(),
            Ins::PushS(_) | Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => {}
            Ins::Simple(h) if *h == "op_uruk_on" || *h == "op_uruk_public" => {}
            _ => break,
        }
    }
    None
}

/// External values are strict at Uruk's trust boundaries.  `params` contains
/// route/action/worker entry labels; `results` additionally contains labels
/// whose return value crosses a worker or saved-Weave boundary.  Dynamic fn
/// cells remain for the host's runtime schema checks.
fn uruk_boundaries(p: &Program) -> (HashSet<usize>, HashSet<usize>) {
    let mut params = HashSet::new();
    let mut results = HashSet::new();
    for (i, r) in p.ins.iter().enumerate() {
        if let Ins::Simple(h) = &r.op {
            let entry = matches!(*h,
                "op_uruk_page" | "op_uruk_api" | "op_uruk_action" |
                "op_uruk_worker" | "op_uruk_on" | "op_uruk_job" | "op_uruk_every");
            if entry {
                if let Some(pc) = uruk_label_before(p, i) {
                    params.insert(pc);
                    if matches!(*h, "op_uruk_worker" | "op_uruk_on" | "op_uruk_job" | "op_uruk_every") {
                        results.insert(pc);
                    }
                }
            }
        }
        if let Ins::Weave(tasks) = &r.op {
            for t in tasks {
                params.insert(t.pc);
                results.insert(t.pc);
            }
        }
        if let Some(tasks) = &r.weave {
            for t in tasks {
                params.insert(t.pc);
                results.insert(t.pc);
            }
        }
    }
    (params, results)
}

/// Post-merge pass: propagate compile-time strictness, reject implicit
/// coercion of strict values, then erase the STRICT/LOOSE markers (the feature
/// is purely static — no runtime representation).
pub fn check_strictness(p: &mut Program) -> Result<(), Diagnostic> {
    let uruk = p.ops().any(|i| matches!(i, Ins::Simple(h) if h.starts_with("op_uruk_")));
    if !uruk && !p.ops().any(|i| matches!(i, Ins::Strict)) {
        return Ok(()); // nothing strict anywhere: no analysis, no behavior change
    }
    let (uruk_params, uruk_results) = if uruk { uruk_boundaries(p) } else { (HashSet::new(), HashSet::new()) };
    let dbg = std::env::var("NK_DEBUG_STRICT").is_ok();
    index(p); // the stored body ids are what this pass reads
    let mut label_pcs: Vec<usize> = p.labels.values().copied().collect();
    label_pcs.push(0);
    label_pcs.sort_unstable();
    label_pcs.dedup();
    let arity_at = |pc: usize| -> usize {
        let mut best: Option<(usize, usize)> = None;
        for (lpc, m) in p.labels_with_params() {
            if lpc <= pc && best.map_or(true, |(b, _)| lpc > b) {
                best = Some((lpc, m.params.len()));
            }
        }
        best.map(|(_, n)| n).unwrap_or(0)
    };
    // param variable key for seeding a body's incoming cells
    let param_key = |pc: usize, k: usize| -> String {
        match p.params_of(pc)
            .and_then(|ps| ps.get(k))
        {
            Some(Param::Local(n)) => format!("L{}:{}", p.ins[pc].body, n),
            Some(Param::Global(n)) => format!("S:{}", n),
            _ => format!("L{}:arg{}", p.ins[pc].body, k),
        }
    };
    // the quoted label feeding a callback op (its PushAddr is the last one
    // pushed before the op, so scan back over push instructions)
    let feeding_addr = |i: usize| -> Option<String> {
        let mut j = i;
        while j > 0 {
            j -= 1;
            if let Ins::PushAddr(l) = &p.ins[j].op {
                return Some(l.clone());
            }
            if matches!(
                p.ins[j].op,
                Ins::PushI(_) | Ins::PushF(_) | Ins::PushS(_) | Ins::LocalGetI(_) | Ins::GetV(_) | Ins::LocalGet(_)
            ) {
                continue;
            }
            break;
        }
        None
    };
    // demangle "<mod>:<name>" merged-TU label names for display (mods and
    // label names cannot contain ':')
    let disp = |l: &str| -> String {
        match l.split_once(':') {
            Some((_, rest)) => rest.to_string(),
            None => l.to_string(),
        }
    };
    let local_key = |i: usize, id: usize| -> String {
        let body = p.ins[i].body;
        let name = p.local_names_of(body)
            .and_then(|ns| ns.get(id))
            .cloned()
            .unwrap_or_else(|| format!("slot{}", id));
        format!("L{}:{}", body, name)
    };

    // ---- weave task boundaries (Nmerkar-Uruk "Compiler work required" 1) ----
    // The scheduler runs each task body on a fresh stack: the guarded param
    // pops at the body's start receive, in declared order, the results of the
    // tasks the WeaveMeta `inputs` name — for a fanout task (`count > 1`) the
    // first input is iterated and each element becomes the first param
    // (elements of a strict collection are strict), the rest are broadcast
    // whole. The linear scan cannot follow that scheduling: task labels
    // declare no label_meta params, so `arity_at` seeds their bodies empty
    // and the first guarded pop used to poison them — nothing crossed a task
    // boundary. Here the bodies are seeded with their declared input cells,
    // and a producer whose ret is strict taints the receiving task's params
    // (below, at the Weave instruction — which sits after every task body in
    // pc order, so all rets of the round are already known).
    let mut task_ins: HashMap<usize, usize> = HashMap::new(); // task pc → input count
    for r in &p.ins {
        if let Ins::Weave(tasks) = &r.op {
            for t in tasks {
                task_ins.entry(t.pc).or_insert(t.inputs.len());
            }
        }
        if let Some(tasks) = &r.weave {
            for t in tasks {
                task_ins.entry(t.pc).or_insert(t.inputs.len());
            }
        }
    }
    // the var key the task at `pc` binds its k-th input to: the guarded pop
    // at pc+(n-1-k) (the parser emits the binds reversed, guard k)
    let task_param_key = |pc: usize, k: usize, n: usize| -> String {
        let at = pc + (n - 1 - k);
        match p.ins.get(at).map(|r| r.op.clone()) {
            Some(Ins::LocalSetI(id)) => local_key(at, id),
            Some(Ins::SetV(nm)) => format!("S:{}", nm),
            Some(Ins::LocalSet(nm)) => format!("L{}:{}", p.ins[at].body, nm),
            _ => format!("L{}:arg{}", p.ins[pc].body, k),
        }
    };
    let disp_label = |pc: usize| -> String {
        p.name_opt(pc).unwrap_or_else(|| format!("pc{}", pc))
    };
    // var key → (producing task, consuming task) for the diagnostics
    let mut edge_note: WeaveEdges = HashMap::new();
    if uruk {
        // Seed provenance before the first body walk.  With Uruk's implicit
        // boundary taint there may be no marker change to force a second
        // round, but the diagnostic still has to name both task labels.
        let mut note_tasks = |tasks: &[WeaveMeta]| {
            for t in tasks {
                for (k, &j) in t.inputs.iter().enumerate() {
                    if let Some(prod) = tasks.get(j) {
                        edge_note.insert(
                            task_param_key(t.pc, k, t.inputs.len()),
                            (disp_label(prod.pc), disp_label(t.pc)),
                        );
                    }
                }
            }
        };
        for r in &p.ins {
            if let Ins::Weave(tasks) = &r.op { note_tasks(tasks); }
            if let Some(tasks) = &r.weave { note_tasks(tasks); }
        }
    }

    // A named value published by `show` is a client boundary even when its
    // producer was a literal or a local computation.  Remember its variable
    // key so the store itself carries the strict marker into later uses.
    let mut public_vars: HashSet<String> = HashSet::new();
    if uruk {
        for (i, r) in p.ins.iter().enumerate() {
            if !matches!(&r.op, Ins::Simple(h) if *h == "op_uruk_show") { continue; }
            let mut j = i;
            let mut found_name = false;
            while j > 0 {
                j -= 1;
                match &p.ins[j].op {
                    Ins::PushS(_) => { found_name = true; break; }
                    Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => {}
                    _ => break,
                }
            }
            if !found_name { continue; }
            while j > 0 {
                j -= 1;
                match &p.ins[j].op {
                    Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => {}
                    _ => break,
                }
            }
            let key = match p.ins[j].op.clone() {
                Ins::LocalSetI(id) | Ins::LocalGetI(id) => Some(local_key(j, id)),
                Ins::LocalSet(name) | Ins::LocalGet(name) => Some(format!("L{}:{}", p.ins[j].body, name)),
                Ins::SetV(name) | Ins::GetV(name) => Some(format!("S:{}", name)),
                _ => None,
            };
            if let Some(key) = key { public_vars.insert(key); }
        }
    }

    // fixpoint summaries (monotone: bits only ever turn on)
    let mut param_taint: HashMap<(usize, usize), bool> = HashMap::new(); // (label pc, param idx)
    let mut ret_region: HashMap<usize, bool> = HashMap::new(); // label pc -> its own rets
    let mut ret_body: HashMap<usize, bool> = HashMap::new(); // body owner pc -> any ret in body
    // Uruk's host and scheduler are typed adapters: their incoming values
    // start strict, and worker/task results start strict when delivered to
    // another task or to the host.  This is scoped to Uruk programs; ordinary
    // Nmerkar keeps its explicit-marker behavior.
    for &pc in &uruk_params {
        let n = task_ins.get(&pc).copied().unwrap_or_else(|| p.param_count(pc));
        for k in 0..n { param_taint.insert((pc, k), true); }
    }
    for &pc in &uruk_results {
        ret_region.insert(pc, true);
        ret_body.insert(pc, true);
        if let Some(ins) = p.ins.get(pc) { ret_body.insert(ins.body, true); }
    }
    let taint_param = |tp: usize,
                           k: usize,
                           param_taint: &mut HashMap<(usize, usize), bool>|
     -> bool {
        if param_taint.get(&(tp, k)).copied().unwrap_or(false) {
            false
        } else {
            param_taint.insert((tp, k), true);
            true
        }
    };

    for _round in 0..(2 + p.labels.len()).min(64) {
        let mut changed = false;
        let mut vars: HashMap<String, bool> = HashMap::new();
        let mut stack: Option<Vec<SEntry>> = Some(Vec::new());
        let mut marks: Vec<usize> = Vec::new();
        for i in 0..p.ins.len() {
            if label_pcs.binary_search(&i).is_ok() {
                // a task body is seeded with its declared input cells (their
                // strictness is the param taint the weave edges below feed);
                // every other body with the positional arity heuristic
                let task_n = task_ins.get(&i).copied();
                let n = task_n.unwrap_or_else(|| arity_at(i));
                let seeded: Vec<SEntry> = (0..n)
                    .map(|k| SEntry {
                        strict: param_taint.get(&(i, k)).copied().unwrap_or(false),
                        addr: false,
                        prov: vec![match task_n {
                            Some(n) => task_param_key(i, k, n),
                            None => param_key(i, k),
                        }],
                    })
                    .collect();
                stack = Some(seeded);
                marks.clear();
            }
            if let Some(tasks) = &p.ins[i].weave {
                // `save` lowers to object construction rather than Ins::Weave.
                // Propagate the same task-edge taint without changing the
                // saved object's stack effect.
                for t in tasks {
                    for (k, &j) in t.inputs.iter().enumerate() {
                        let Some(prod) = tasks.get(j) else { continue };
                        if ret_region.get(&prod.pc).copied().unwrap_or(false) {
                            changed |= taint_param(t.pc, k, &mut param_taint);
                            edge_note
                                .entry(task_param_key(t.pc, k, t.inputs.len()))
                                .or_insert((disp_label(prod.pc), disp_label(t.pc)));
                        }
                    }
                    if ret_region.get(&t.pc).copied().unwrap_or(false) {
                        vars.insert(format!("S:{}", t.name), true);
                    }
                }
            }
            match p.ins[i].op.clone() {
                Ins::PushI(_) | Ins::PushF(_) | Ins::PushS(_) => {
                    if let Some(s) = stack.as_mut() {
                        s.push(SEntry { strict: false, addr: false, prov: vec![] });
                    }
                }
                Ins::PushAddr(_) => {
                    if let Some(s) = stack.as_mut() {
                        s.push(SEntry { strict: false, addr: true, prov: vec![] });
                    }
                }
                Ins::Strict => {
                    if dbg {
                        eprintln!("[strict pc{}] mark", i);
                    }
                    if let Some(e) = stack.as_mut().and_then(|s| s.last_mut()) {
                        e.strict = true;
                    }
                }
                Ins::Loose => {
                    if dbg {
                        eprintln!("[strict pc{}] clear", i);
                    }
                    if let Some(e) = stack.as_mut().and_then(|s| s.last_mut()) {
                        e.strict = false;
                    }
                }
                Ins::Simple(h) => {
                    if p.ins[i].param_guard.is_some() {
                        // guarded param pop (_! discard)
                        if let Some(s) = stack.as_mut() {
                            s.pop();
                        }
                        continue;
                    }
                    if h == "op_drop" {
                        if let Some(s) = stack.as_mut() {
                            s.pop();
                        }
                        continue;
                    }
                    let eff = if h == "op_fmt" {
                        fmt_site_effect(p, i)
                    } else if h == "op_uruk_show" {
                        // `push-source-name` adds the public name above the
                        // value; both operands are consumed by `show`.
                        Some((2, 0))
                    } else {
                        helper_effect(h)
                    };
                    let cb = if is_callback_op(h) { feeding_addr(i) } else { None };
                    match (stack.take(), eff) {
                        (None, _) => stack = None,
                        (_, None) => stack = None, // unknown effect: poison
                        (Some(mut s), Some((pops, pushes))) => {
                            if s.len() < pops as usize {
                                stack = None;
                                continue;
                            }
                            let ops: Vec<SEntry> = s.split_off(s.len() - pops as usize);
                            let boundary_value = match h {
                                "op_uruk_input" | "op_uruk_read" | "op_uruk_urfield" | "op_uruk_urfields" | "op_uruk_urinvoke" | "op_uruk_result" | "op_uruk_me" => true,
                                "op_uruk_show" => ops.first().map(|e| !e.addr).unwrap_or(false),
                                _ => false,
                            };
                            let val_strict = boundary_value || ops.iter().any(|e| e.strict && !e.addr);
                            let mut provs: Vec<String> = Vec::new();
                            for e in &ops {
                                if !e.addr {
                                    provs.extend(e.prov.iter().cloned());
                                }
                            }
                            if val_strict {
                                if is_coercing(h) {
                                    return Err(strict_err(&strict_op_mnem(h), "a strict value", &provs, p.ins[i].line, &edge_note));
                                }
                                for k in &provs {
                                    vars.insert(k.clone(), true);
                                }
                                if let Some(l) = &cb {
                                    if let Some(&tp) = p.labels.get(l) {
                                        let n = p.param_count(tp);
                                        for k in 0..n {
                                            changed |= taint_param(tp, k, &mut param_taint);
                                        }
                                    }
                                }
                            }
                            // truthiness over a callback's returned value
                            if let Some(l) = &cb {
                                if matches!(h, "op_filter" | "op_some" | "op_every") {
                                    if let Some(&tp) = p.labels.get(l) {
                                        if ret_region.get(&tp).copied().unwrap_or(false) {
                                            return Err(user_diag!(
                                                "parse",
                                                Some(p.ins[i].line),
                                                "strict: label '{}' returns a strict value and `{}` applies truthiness to it — return an explicit comparison from the label, or apply `loose` before its `ret`",
                                                disp(l),
                                                strict_op_mnem(h)
                                            ));
                                        }
                                    }
                                }
                            }
                            for _ in 0..pushes {
                                s.push(SEntry { strict: val_strict, addr: false, prov: vec![] });
                            }
                            stack = Some(s);
                        }
                    }
                }
                Ins::If => {
                    // [cond, body_addr] -> : cond is the deeper cell
                    if let Some(mut s) = stack.take() {
                        if s.len() < 2 {
                            stack = None;
                        } else {
                            let cond = s[s.len() - 2].clone();
                            if cond.strict && !cond.addr {
                                return Err(strict_err("if", "a strict condition", &cond.prov, p.ins[i].line, &edge_note));
                            }
                            s.truncate(s.len() - 2);
                            stack = Some(s);
                        }
                    }
                }
                Ins::IfElse => {
                    // [cond, then_addr, else_addr] ->
                    if let Some(mut s) = stack.take() {
                        if s.len() < 3 {
                            stack = None;
                        } else {
                            let cond = s[s.len() - 3].clone();
                            if cond.strict && !cond.addr {
                                return Err(strict_err("if_else", "a strict condition", &cond.prov, p.ins[i].line, &edge_note));
                            }
                            s.truncate(s.len() - 3);
                            stack = Some(s);
                        }
                    }
                }
                Ins::While => {
                    // [cond_addr, body_addr] -> : both are addresses; the
                    // cond label's returned value gets truthiness-tested
                    if let Some(mut s) = stack.take() {
                        if s.len() < 2 {
                            stack = None;
                        } else {
                            s.truncate(s.len() - 2);
                            stack = Some(s);
                        }
                    }
                    if i >= 2 {
                        if let Ins::PushAddr(cl) = &p.ins[i - 2].op {
                            if let Some(&tp) = p.labels.get(cl) {
                                if ret_region.get(&tp).copied().unwrap_or(false) {
                                    return Err(user_diag!(
                                        "parse",
                                        Some(p.ins[i].line),
                                        "strict: label '{}' returns a strict value and `while` applies truthiness to it — return an explicit comparison from the label, or apply `loose` before its `ret`",
                                        disp(cl)
                                    ));
                                }
                            }
                        }
                    }
                }
                Ins::For => {
                    // [count, body_addr] -> : count is used raw (no
                    // coercion), but a strict count still contaminates
                    if let Some(mut s) = stack.take() {
                        if s.len() < 2 {
                            stack = None;
                        } else {
                            let cnt = s[s.len() - 2].clone();
                            if cnt.strict && !cnt.addr {
                                for k in &cnt.prov {
                                    vars.insert(k.clone(), true);
                                }
                            }
                            s.truncate(s.len() - 2);
                            stack = Some(s);
                        }
                    }
                }
                Ins::Call(l) => {
                    let tp = p.labels.get(&l).copied();
                    let arity = tp
                        .map(|t| p.param_count(t))
                        .unwrap_or(0);
                    match stack.take() {
                        None => {}
                        Some(mut s) => {
                            if s.len() < arity || tp.is_none() {
                                stack = None;
                            } else {
                                let tp = tp.unwrap();
                                let args: Vec<SEntry> = s.split_off(s.len() - arity);
                                let any_strict = args.iter().any(|e| e.strict && !e.addr);
                                if any_strict {
                                    for e in &args {
                                        if e.addr {
                                            continue;
                                        }
                                        for k in &e.prov {
                                            vars.insert(k.clone(), true);
                                        }
                                    }
                                    for k in 0..arity {
                                        changed |= taint_param(tp, k, &mut param_taint);
                                    }
                                }
                                let res = ret_body.get(&tp).copied().unwrap_or(false);
                                s.push(SEntry { strict: res, addr: false, prov: vec![] });
                                stack = Some(s);
                            }
                        }
                    }
                }
                Ins::Weave(tasks) => {
                    // task-boundary propagation (see `task_ins` above): every
                    // producer whose ret is strict taints the receiving
                    // task's input params — a fanout's first input delivers
                    // the *elements* of the producer's result, which under
                    // this pass's model are strict exactly when the result
                    // is, so the rule is one bit per edge either way. The
                    // task results also land in the shared vars named after
                    // the tasks (gen: uf_sh_set) and the terminal task's
                    // result is pushed.
                    for t in &tasks {
                        for (k, &j) in t.inputs.iter().enumerate() {
                            let Some(prod) = tasks.get(j) else { continue };
                            if ret_region.get(&prod.pc).copied().unwrap_or(false) {
                                changed |= taint_param(t.pc, k, &mut param_taint);
                                edge_note
                                    .entry(task_param_key(t.pc, k, t.inputs.len()))
                                    .or_insert((disp_label(prod.pc), disp_label(t.pc)));
                            }
                        }
                        if ret_region.get(&t.pc).copied().unwrap_or(false) {
                            vars.insert(format!("S:{}", t.name), true);
                        }
                    }
                    let term = tasks
                        .last()
                        .map_or(false, |t| ret_region.get(&t.pc).copied().unwrap_or(false));
                    match stack.take() {
                        None => {}
                        Some(mut s) => {
                            s.push(SEntry { strict: term, addr: false, prov: vec![] });
                            stack = Some(s);
                        }
                    }
                }
                Ins::CallExt(_) | Ins::Sys(_) | Ins::Send | Ins::Extern(_) => {
                    stack = None;
                }
                Ins::Ret => {
                    if let Some(s) = &stack {
                        if s.last().map(|e| e.strict && !e.addr).unwrap_or(false) {
                            let lpc = label_pcs.iter().rev().find(|&&c| c <= i).copied().unwrap_or(0);
                            if !ret_region.get(&lpc).copied().unwrap_or(false) {
                                ret_region.insert(lpc, true);
                                changed = true;
                            }
                            let b = p.ins[i].body;
                            if !ret_body.get(&b).copied().unwrap_or(false) {
                                ret_body.insert(b, true);
                                changed = true;
                            }
                        }
                    }
                    stack = None;
                    marks.clear();
                }
                Ins::Break | Ins::Cont | Ins::Goto(_) => {
                    stack = None;
                }
                Ins::Flush => { /* materialization boundary: shape and taints preserved */ }
                Ins::ListStart | Ins::DictStart => match stack.as_ref() {
                    Some(s) => marks.push(s.len()),
                    None => marks.push(usize::MAX),
                },
                Ins::ListLit | Ins::DictLit => {
                    let m = marks.pop();
                    match (m, stack.as_mut()) {
                        (Some(usize::MAX), _) => stack = None,
                        (Some(m), Some(s)) => {
                            if s.len() < m {
                                stack = None;
                            } else {
                                let elems: Vec<SEntry> = s.split_off(m);
                                let any = elems.iter().any(|e| e.strict && !e.addr);
                                if any {
                                    for e in &elems {
                                        if e.addr {
                                            continue;
                                        }
                                        for k in &e.prov {
                                            vars.insert(k.clone(), true);
                                        }
                                    }
                                }
                                s.push(SEntry { strict: any, addr: false, prov: vec![] });
                            }
                        }
                        _ => {}
                    }
                }
                Ins::SetV(n) => {
                    let key = format!("S:{}", n);
                    if p.ins[i].param_guard.is_some() {
                        // guarded param pop: consumes one incoming cell
                        match stack.as_mut() {
                            Some(s) => match s.pop() {
                                Some(mut e) => {
                                    if e.strict || public_vars.contains(&key) {
                                        e.strict = true;
                                        vars.insert(key, true);
                                    } else {
                                        vars.remove(&key);
                                    }
                                }
                                None => stack = None,
                            },
                            None => {}
                        }
                    } else if let Some(s) = stack.as_mut() {
                        // v15.1: shared stores pass through — the value stays
                        // on the abstract stack (peek, taint, leave)
                        if let Some(top) = s.last_mut() {
                            if top.strict || public_vars.contains(&key) {
                                top.strict = true;
                                vars.insert(key.clone(), true);
                            } else {
                                vars.remove(&key);
                            }
                            if !top.prov.contains(&key) {
                                top.prov.push(key);
                            }
                        }
                    }
                }
                Ins::GetV(n) => {
                    let key = format!("S:{}", n);
                    if let Some(s) = stack.as_mut() {
                        let t = vars.get(&key).copied().unwrap_or(false);
                        s.push(SEntry { strict: t, addr: false, prov: vec![key] });
                    }
                }
                Ins::LocalSetI(id) => {
                    let key = local_key(i, id);
                    if p.ins[i].param_guard.is_some() {
                        // guarded param pop: consumes one incoming cell
                        match stack.as_mut() {
                            Some(s) => match s.pop() {
                                Some(mut e) => {
                                    if e.strict || public_vars.contains(&key) {
                                        e.strict = true;
                                        vars.insert(key, true);
                                    } else {
                                        vars.remove(&key);
                                    }
                                }
                                None => stack = None,
                            },
                            None => {}
                        }
                    } else if let Some(s) = stack.as_mut() {
                        if let Some(top) = s.last_mut() {
                            if top.strict || public_vars.contains(&key) {
                                top.strict = true;
                                vars.insert(key.clone(), true);
                            } else {
                                vars.remove(&key);
                            }
                            if !top.prov.contains(&key) {
                                top.prov.push(key);
                            }
                        }
                    }
                }
                Ins::LocalGetI(id) => {
                    let key = local_key(i, id);
                    if let Some(s) = stack.as_mut() {
                        let t = vars.get(&key).copied().unwrap_or(false);
                        s.push(SEntry { strict: t, addr: false, prov: vec![key] });
                    }
                }
                Ins::LocalSet(n) => {
                    let key = format!("L{}:{}", p.ins[i].body, n);
                    if let Some(s) = stack.as_mut() {
                        if let Some(top) = s.last_mut() {
                            if top.strict || public_vars.contains(&key) {
                                top.strict = true;
                                vars.insert(key.clone(), true);
                            } else {
                                vars.remove(&key);
                            }
                            if !top.prov.contains(&key) {
                                top.prov.push(key);
                            }
                        }
                    }
                }
                Ins::LocalGet(n) => {
                    let key = format!("L{}:{}", p.ins[i].body, n);
                    if let Some(s) = stack.as_mut() {
                        let t = vars.get(&key).copied().unwrap_or(false);
                        s.push(SEntry { strict: t, addr: false, prov: vec![key] });
                    }
                }
                Ins::AtomicAdd(n, inc) => {
                    // x++ / x+= : raw i64 RMW (no coercion); a strict delta
                    // flows into the var, the pushed result is the old value
                    let key = format!("S:{}", n);
                    let old = vars.get(&key).copied().unwrap_or(false);
                    if let Some(s) = stack.as_mut() {
                        if !inc {
                            match s.pop() {
                                Some(d) => {
                                    if d.strict && !d.addr {
                                        vars.insert(key.clone(), true);
                                    }
                                }
                                None => {
                                    stack = None;
                                    continue;
                                }
                            }
                        }
                        s.push(SEntry { strict: old, addr: false, prov: vec![key] });
                    }
                }
                Ins::Nop
                | Ins::IncLocal(_)
                | Ins::AddLocal(_)
                | Ins::IncGlobal(_)
                | Ins::AddGlobal(_) => {}
            }
        }
        if dbg {
            eprintln!(
                "[strict] round: params={:?} ret_region={:?} ret_body={:?}",
                param_taint, ret_region, ret_body
            );
        }
        if !changed {
            break;
        }
    }
    // the summary the uruk pass reads for worker signatures and weave graph
    // edges: which labels' rets are strict, sorted for a deterministic plan.
    // Nothing is recorded for a program with no markers (the early return),
    // and nothing is emitted into the dump — ordinary programs keep their
    // image byte-identical.
    if !ret_region.is_empty() {
        let mut rets: Vec<usize> = ret_region.iter().filter(|(_, &b)| b).map(|(&pc, _)| pc).collect();
        rets.sort_unstable();
        rets.dedup();
        p.strict_rets = rets;
    }
    // erase the markers: strictness is purely compile-time
    for ins in p.ins.iter_mut() {
        if matches!(ins.op, Ins::Strict | Ins::Loose) {
            ins.op = Ins::Nop;
        }
    }

    Ok(())
}
/// The `strict` pass: propagate compile-time strictness, reject implicit
/// coercion of strict values, then erase the STRICT/LOOSE markers.
pub fn run(p: &mut Program, _cx: &super::Ctx) -> Result<(), Diagnostic> {
    check_strictness(p)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ast::StructMap;
    use crate::front::merge::merge_tus;
    use crate::lex::lex_source;
    use crate::parse::parse;
    use crate::sandbox::Caps;
    use std::collections::HashMap;

    // the single-TU pipeline the strictness tests in parse.rs use: parse,
    // merge, then this pass
    fn parse_src(src: &str) -> Program {
        let caps = Caps::unrestricted();
        let mut structs: StructMap = HashMap::new();
        let tu = parse(lex_source(src), &mut structs, &caps);
        merge_tus(vec![tu], &["main".to_string()], &[false]).expect("the merge pass accepts this program")
    }

    fn strict_err_of(src: &str) -> String {
        let mut p = parse_src(src);
        check_strictness(&mut p)
            .err()
            .expect("the strictness pass rejects this program")
            .message
    }

    // v16.2 effect coverage: `split` and `slice` once had no/partial static
    // effects, so a strict value flowing into them poisoned the walk instead
    // of being rejected — SPEC "Strictness" lists both in the string-context
    // compile-error set.
    #[test]
    fn strict_rejects_split_and_slice_string_context() {
        assert_eq!(
            strict_err_of("entry:\n  \"a,b\" strict \",\" split print\n  ret\n"),
            "strict: a strict value cannot be implicitly coerced by `split` — convert explicitly (parse_int/parse_float/format_int/format_float, structural_equal), or apply `loose` first"
        );
        // the strict SEQUENCE operand: with the stale (2,1) effect it sat
        // below the checked window; (3,1) covers all three operands
        assert_eq!(
            strict_err_of("entry:\n  \"hi\" strict 0 1 slice print\n  ret\n"),
            "strict: a strict value cannot be implicitly coerced by `slice` — convert explicitly (parse_int/parse_float/format_int/format_float, structural_equal), or apply `loose` first"
        );
        // a strict BOUND operand was already inside the window — must stay rejected
        assert!(strict_err_of("entry:\n  \"hi\" 0 1 strict slice print\n  ret\n")
            .starts_with("strict: a strict value cannot be implicitly coerced by `slice`"));
    }

    // FMT: no fixed registry effect (1 + directive count of the format
    // string); with a literal fmt operand the site shape is static and a
    // strict argument is rejected per SPEC. A variable fmt keeps the
    // poisoning fallback (no error, no propagation).
    #[test]
    fn strict_rejects_format_args_when_the_fmt_string_is_a_literal() {
        assert_eq!(
            strict_err_of("entry:\n  1 strict \"%d\" format print\n  ret\n"),
            "strict: a strict value cannot be implicitly coerced by `format` — convert explicitly (parse_int/parse_float/format_int/format_float, structural_equal), or apply `loose` first"
        );
        // two directives: both argument cells are inside the window
        assert!(strict_err_of("entry:\n  1 2 strict \"%d %d\" format print\n  ret\n")
            .starts_with("strict: a strict value cannot be implicitly coerced by `format`"));
        // non-literal fmt (the format string from a variable): the site
        // shape is runtime-known only — poisoned, exactly as before
        let mut p = parse_src("entry:\n  \"%d\" fmt!\n  1 strict x!\n  x fmt format print\n  ret\n");
        check_strictness(&mut p).expect("a variable format string keeps the poisoning fallback");
    }

    // the accepting paths: `loose` before the op, and values that were never
    // strict (t17_strict.n's format idiom) — non-strict programs keep their
    // semantics.
    #[test]
    fn strict_accepts_loose_split_slice_and_format() {
        let mut p = parse_src(
            "entry:\n  \"41\" strict parse_int loose \"s1: %d\\n\" format print\n  \
             \"a,b\" strict loose \",\" split print\n  \
             \"hi\" strict loose 0 1 slice print\n  ret\n",
        );
        check_strictness(&mut p).expect("loose values pass through every string-context op");
    }

    // the directive-count rule must mirror the runtimes' uf_count/fmtCount
    // exactly (the count decides the pops, so a divergence mis-shapes the
    // site): `%%` pops nothing, flags are skipped, `*` pops a width.
    #[test]
    fn fmt_directives_mirror_the_runtime_count() {
        assert_eq!(fmt_directives(""), 0);
        assert_eq!(fmt_directives("no directives"), 0);
        assert_eq!(fmt_directives("%%"), 0);
        assert_eq!(fmt_directives("100%% done"), 0);
        assert_eq!(fmt_directives("%d"), 1);
        assert_eq!(fmt_directives("%d %s"), 2);
        assert_eq!(fmt_directives("%-+ #0d"), 1);
        assert_eq!(fmt_directives("%*d"), 2);
        assert_eq!(fmt_directives("a%%b%d"), 1);
        assert_eq!(fmt_directives("width %*d and %*s"), 4);
        // a trailing lone `%` counts, as uf_count's does (the pop happens
        // whether or not the engine consumes the arg)
        assert_eq!(fmt_directives("trailing %"), 1);
    }

    #[test]
    fn strict_rejects_saved_weave_task_edges() {
        let message = strict_err_of(
            "weave\n  source:\n    ret \"x\" strict\n  consumer: source!\n    ret source 1 add\nsave w!\nret\n",
        );
        assert!(message.contains("`add`"), "{}", message);
        assert!(message.contains("task 'source'"), "{}", message);
        assert!(message.contains("task 'consumer'"), "{}", message);
    }

    #[test]
    fn strict_accepts_explicit_loose_saved_weave_edges() {
        let mut p = parse_src(
            "weave\n  source:\n    ret \"x\" strict\n  consumer: source!\n    ret source loose 1 add\nsave w!\nret\n",
        );
        check_strictness(&mut p).expect("an explicit loose conversion accepts the task edge");
    }
}
