//! The scope pass: which body every instruction belongs to, and which names
//! are that body's locals (resolved to frame slots) or program-wide shared
//! variables. Runs once, after the translation units are merged.

use crate::ast::*;
use crate::diag::Diagnostic;
use crate::user_diag;
use std::collections::HashMap;

/// Map each instruction index to its owning call body's entry pc (steps 1-3 of
/// resolve_locals, shared with the strictness pass). A "call body" is a group
/// of labels sharing one local-variable frame: each CALL target (or pc 0 / the
/// entry label / a weave task / an export) starts a body; PushAddr targets
/// (if/while/for continuations) merge into the referencing body via union-find.
/// Fill what the backends read per instruction (`front::index`): each
/// instruction's call body, and each list/dict literal's matching start.
/// Runs once the program is merged and before any backend sees it; passes
/// that rewrite instruction positions re-run it.
pub fn index(p: &mut Program) {
    let bodies = compute_ins_body(p);
    for (r, b) in p.ins.iter_mut().zip(bodies) {
        r.body = b;
    }
    let mut starts: Vec<usize> = Vec::new();
    for (i, r) in p.ins.iter_mut().enumerate() {
        match r.op {
            Ins::ListStart | Ins::DictStart => starts.push(i),
            Ins::ListLit | Ins::DictLit => {
                r.lit_start = Some(starts.pop().expect("list/dict literal without its start"));
            }
            _ => {}
        }
    }
}

pub fn compute_ins_body(p: &Program) -> Vec<usize> {
    let mut call_entries: std::collections::HashSet<usize> = std::collections::HashSet::new();
    call_entries.insert(0);
    if let Some(el) = &p.entry_label {
        if let Some(&pc) = p.labels.get(el) {
            call_entries.insert(pc);
        }
    }
    for ins in p.ops() {
        if let Ins::Call(l) = ins {
            if let Some(&pc) = p.labels.get(l) {
                call_entries.insert(pc);
            }
        }
    }
    for ins in p.ops() {
        if let Ins::Weave(tasks) = ins {
            for t in tasks {
                call_entries.insert(t.pc);
            }
        }
    }
    for (_, l) in &p.exports {
        if let Some(&pc) = p.labels.get(l) {
            call_entries.insert(pc);
        }
    }

    let mut all_label_pcs: Vec<usize> = p.labels.values().copied().collect();
    all_label_pcs.push(0);
    all_label_pcs.sort();
    all_label_pcs.dedup();

    // Step 1: initial assignment by position (nearest preceding call entry).
    let mut label_body: HashMap<usize, usize> = HashMap::new();
    {
        let mut cur_body = 0usize;
        for &pc in &all_label_pcs {
            if call_entries.contains(&pc) {
                cur_body = pc;
            }
            label_body.insert(pc, cur_body);
        }
    }

    // Step 2: union-find merge over PushAddr references — continuation labels
    // can be mutually referenced (if/else webs), so a naive reassign loop
    // oscillates. Each component takes the earliest positional body.
    {
        let mut parent: HashMap<usize, usize> = HashMap::new();
        for &pc in &all_label_pcs {
            parent.insert(pc, pc);
        }
        fn find(parent: &mut HashMap<usize, usize>, x: usize) -> usize {
            let mut root = x;
            loop {
                let p = *parent.get(&root).unwrap_or(&root);
                if p == root { break; }
                root = p;
            }
            let mut cur = x;
            while cur != root {
                let next = *parent.get(&cur).unwrap_or(&root);
                parent.insert(cur, root);
                cur = next;
            }
            root
        }
        let ranges: Vec<(usize, usize)> = all_label_pcs.iter().copied().zip({
            let mut nexts = all_label_pcs.iter().copied().skip(1).collect::<Vec<_>>();
            nexts.push(p.ins.len());
            nexts.into_iter()
        }).collect();
        for &(lpc, end) in &ranges {
            let lroot = find(&mut parent, lpc);
            for i in lpc..end.min(p.ins.len()) {
                if let Ins::PushAddr(target) = &p.ins[i].op {
                    if let Some(&target_pc) = p.labels.get(target) {
                        let troot = find(&mut parent, target_pc);
                        if troot != lroot {
                            parent.insert(troot, lroot);
                        }
                    }
                }
            }
        }
        let mut comp_body: HashMap<usize, usize> = HashMap::new();
        for &pc in &all_label_pcs {
            let root = find(&mut parent, pc);
            let pos = *label_body.get(&pc).unwrap_or(&0);
            let e = comp_body.entry(root).or_insert(pos);
            if pos < *e { *e = pos; }
        }
        for &pc in &all_label_pcs {
            let root = find(&mut parent, pc);
            if let Some(&b) = comp_body.get(&root) {
                label_body.insert(pc, b);
            }
        }
    }

    // Step 3: per-instruction body = nearest preceding label's body.
    let mut ins_body: Vec<usize> = vec![0usize; p.ins.len()];
    {
        let mut cur_body = 0usize;
        for i in 0..p.ins.len() {
            if all_label_pcs.contains(&i) {
                if let Some(&b) = label_body.get(&i) {
                    cur_body = b;
                }
            }
            ins_body[i] = cur_body;
        }
    }
    ins_body
}

// v11: resolve implicit local variables into per-call-body slot IDs.
//
// A "call body" is a group of labels that share a single local-variable frame.
// Each CALL target (or the entry label / pc 0) starts a new call body. Labels
// reached via PushAddr (if/while/for bodies) are continuations that share the
// frame of the call body that references them.
//
// To determine ownership, we use a worklist algorithm: starting from each
// call-entry label, we propagate the body ID to all PushAddr targets within
// the same body's instruction range. This correctly handles continuation
// labels that appear after other call entries in the instruction stream.
pub fn resolve_locals(p: &mut Program, extra_shared: std::collections::HashSet<String>) -> Result<(), Diagnostic> {
    if p.ins.is_empty() {
        return Ok(());
    }
    let mut ins_body = compute_ins_body(p);

    // Uruk's public bindings are component-local: two handlers may both show
    // `title`, for example, while their frames remain independent. Record the
    // source names used by `show` so the general multi-body assignment check
    // does not reject that intentional Uruk shape. The later cross-body read
    // check still applies unchanged.
    let has_uruk = p.ops().any(|i| matches!(i, Ins::Simple(h) if h.starts_with("op_uruk_")));
    let mut uruk_show_names = std::collections::HashSet::new();
    if has_uruk {
        for (i, instruction) in p.ins.iter().enumerate() {
            if !matches!(instruction.op, Ins::Simple(h) if h == "op_uruk_show") {
                continue;
            }
            let mut j = i;
            while j > 0 {
                j -= 1;
                match p.ins[j].op {
                    Ins::PushS(idx) => {
                        if let Some(name) = p.strings.get(idx) {
                            uruk_show_names.insert(name.clone());
                        }
                        break;
                    }
                    Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => continue,
                    _ => break,
                }
            }
        }
    }

    // Step 4: Collect local names per body, assigning slot IDs.
    // Step 4.5 (v14): shared-variable scope resolution. A name assigned at
    // top level (body 0) declares a SHARED var (atomic, cross-thread, visible
    // in every body). Plain names inside label bodies resolve to the shared
    // var when one is declared, otherwise to the body's local slot. A name
    // that is only ever assigned in one non-top body is LOCAL to it; using it
    // from another body is a compile-time collision error — declare it shared
    // with a top-level assignment or rename.
    {
        // v14 shared-set: assignments in MAIN'S STRAIGHT-LINE CODE (before the
        // first label body). Label bodies — including quotations that share
        // main's frame (spawn/for/while/if bodies) — keep their names
        // frame-local, matching v13 runtime semantics (each spawned Ctx gets
        // a fresh frame; a quotation's slots are per-invocation).
        let first_label_pc = p.labels.values().copied().min().unwrap_or(p.ins.len());
        let mut shared = extra_shared;
        for (i, ins) in p.ops().enumerate() {
            if i < first_label_pc && p.ins[i].param_guard.is_none() {
                if let Ins::LocalSet(n) = ins {
                    shared.insert(n.clone());
                }
            }
        }
        if std::env::var("NK_DEBUG_SCOPE").is_ok() { eprintln!("[scope] shared={:?}", shared); }
        // per-body param-bound names: a param bind shadows a shared name
        // within its own body (reads there hit the frame slot, not the var)
        let mut body_params: HashMap<usize, std::collections::HashSet<String>> = HashMap::new();
        for (pc, _) in p.ins.iter().enumerate().filter(|(_, r)| r.param_guard.is_some()) {
            if let Some(Ins::LocalSet(n)) = p.op(pc) {
                body_params.entry(ins_body[pc]).or_default().insert(n.clone());
            }
        }
        // per-body name usage (sets and gets) for collision checks
        let mut body_names: HashMap<usize, std::collections::HashSet<String>> = HashMap::new();
        for (i, ins) in p.ops().enumerate() {
            let n = match ins {
                Ins::LocalSet(n) | Ins::LocalGet(n) | Ins::IncLocal(n) | Ins::AddLocal(n) => n.clone(),
                _ => continue,
            };
            body_names.entry(ins_body[i]).or_default().insert(n);
        }
        let mut assigned_in: HashMap<&str, Vec<usize>> = HashMap::new();
        for (i, ins) in p.ops().enumerate() {
            if let Ins::LocalSet(n) = ins {
                if p.ins[i].param_guard.is_some() {
                    continue; // input binds are per-invocation by design
                }
                assigned_in.entry(n.as_str()).or_default().push(ins_body[i]);
            }
        }
        // bound_in: assignments PLUS param binds. A param binds a frame slot,
        // so reads inside its own body resolve to it; a name bound only as
        // another body's param is that body's local (two bodies each binding
        // the same name as a param stays legal — per-invocation slots, not a
        // collision). Feeds the never-assigned and cross-body checks below.
        let mut bound_in: HashMap<&str, Vec<usize>> = HashMap::new();
        for (i, ins) in p.ops().enumerate() {
            if let Ins::LocalSet(n) = ins {
                bound_in.entry(n.as_str()).or_default().push(ins_body[i]);
            }
        }
        if std::env::var("NK_DEBUG_SCOPE").is_ok() { eprintln!("[scope] bound_in={:?}", bound_in); }
        // v14: a plain name assigned (non-param) in MORE THAN ONE body is
        // ambiguous — the bodies are distinct frames at runtime (separate
        // spawn/call contexts), so the writes do not alias. Declare it shared
        // (top-level assignment) or rename.
        for (n, bodies) in &assigned_in {
            if shared.contains(*n) || (has_uruk && uruk_show_names.contains(*n)) {
                continue; // shared vars and component-local Uruk bindings are frame-independent
            }
            let mut distinct: Vec<usize> = bodies.clone();
            distinct.sort();
            distinct.dedup();
            if distinct.len() > 1 {
                let first_line = p
                    .ins
                    .iter()
                    .find(|r| matches!(&r.op, Ins::LocalSet(m) if m.as_str() == *n))
                    .map(|r| r.line);
                return Err(user_diag!(
                    "parse",
                    first_line,
                    "name collision: '{}' is assigned in {} distinct bodies — declare it shared with a top-level assignment, or rename per body",
                    n, distinct.len()
                ));
            }
        }
        let label_of = |body: usize| -> String { format!("body@{}", body) };
        // collision + unresolved checks (every region: the main straight-line
        // and each label body — the shared-set test above is what exempts
        // declared shared vars, not a region skip)
        for (i, ins) in p.ops().enumerate() {
            let b = ins_body[i];
            let n = match ins {
                Ins::LocalSet(n) | Ins::LocalGet(n) | Ins::IncLocal(n) | Ins::AddLocal(n) => n,
                _ => continue,
            };
            if shared.contains(n) {
                continue; // resolves to the shared var everywhere
            }
            let owners = bound_in.get(n.as_str()).cloned().unwrap_or_default();
            if owners.is_empty() {
                return Err(user_diag!("parse", Some(p.ins[i].line), "name '{}' is read but never assigned anywhere — assign it (top level declares a shared var) before use", n));
            }
            // local: every referencing body must be an assigning body
            if !owners.contains(&b) {
                let decl = if owners.len() == 1 {
                    format!("local to {}", label_of(owners[0]))
                } else {
                    format!("assigned in bodies {:?}", owners.iter().map(|o| label_of(*o)).collect::<Vec<_>>())
                };
                return Err(user_diag!(
                    "parse",
                    Some(p.ins[i].line),
                    "name collision: '{}' is {} but used in {} — declare it shared with a top-level assignment, or rename",
                    n, decl, label_of(b)
                ));
            }
        }
        // rewrite: shared names become SetV/GetV
        for (i, ins) in p.ins.iter_mut().enumerate() {
        let is_param_bind = ins.param_guard.is_some();
        let ins = &mut ins.op;
            match ins {
                Ins::LocalSet(n) => {
                    let shadowed = body_params
                        .get(&ins_body[i])
                        .map(|ps| ps.contains(n))
                        .unwrap_or(false);
                    if shared.contains(n) && !is_param_bind && !shadowed {
                        if !p.vars.contains(n) { p.vars.push(n.clone()); }
                        *ins = Ins::SetV(n.clone());
                    }
                }
                Ins::LocalGet(n) => {
                    let shadowed = body_params
                        .get(&ins_body[i])
                        .map(|ps| ps.contains(n))
                        .unwrap_or(false);
                    if shared.contains(n) && !shadowed {
                        if !p.vars.contains(n) { p.vars.push(n.clone()); }
                        *ins = Ins::GetV(n.clone());
                    }
                }
                _ => {}
            }
        }
        // shared RMW pattern rewrite (NO insertions — label/param pcs must
        // stay stable): GetV(n) ADD SetV(n) -> AtomicAdd(n,false);
        // PushI(1) GetV(n) ADD SetV(n) -> AtomicAdd(n,true).
        // The Tok arms already expanded x++/x+= to exactly these triples.
        for i in 0..p.ins.len() {
            let is_add = matches!(&p.ins[i].op, Ins::Simple("op_add"));
            if !is_add { continue; }
            let (pre_get, inc_one) = if i >= 2 && matches!(&p.ins[i-1].op, Ins::GetV(_)) && matches!(&p.ins[i-2].op, Ins::PushI(1)) {
                (i - 1, true)
            } else if i >= 1 && matches!(&p.ins[i-1].op, Ins::GetV(_)) {
                (i - 1, false)
            } else {
                continue;
            };
            let name = match &p.ins[pre_get].op { Ins::GetV(n) => n.clone(), _ => continue };
            let set_at = i + 1;
            let matches_set = matches!(&p.ins[set_at].op, Ins::SetV(m) if *m == name);
            if !matches_set { continue; }
            let one_at = pre_get as i64 - 1;
            let is_inc = inc_one && one_at >= 0 && matches!(&p.ins[one_at as usize].op, Ins::PushI(1));
            p.ins[i].op = Ins::AtomicAdd(name.clone(), is_inc);
            p.ins[set_at].op = Ins::Nop;
            p.ins[pre_get].op = Ins::Nop;
            if is_inc { p.ins[one_at as usize].op = Ins::Nop; }
        }
        // drop Nops; every pc-indexed table (labels and the per-label
        // records — a param bind's guard offset travels on its instruction)
        // is remapped through the compaction so label entries keep pointing
        // at their first instruction — the params were originally missed,
        // leaving stale pcs that attributed wrong arities to shifted labels
        let mut newpc: Vec<usize> = vec![0; p.ins.len()];
        let mut new_body: Vec<usize> = Vec::with_capacity(p.ins.len());
        let mut w = 0;
        for r in 0..p.ins.len() {
            // Labels on a Nop'd instruction (e.g. `full: x++` whose PushI(1)
            // was folded into AtomicAdd) must land on the next kept pc, not 0.
            newpc[r] = w;
            if !matches!(p.ins[r].op, Ins::Nop) {
                p.ins[w] = p.ins[r].clone();
                new_body.push(ins_body[r]);
                w += 1;
            }
        }
        p.ins.truncate(w);
        ins_body.clear();
        ins_body.extend(new_body);
        let map = |pc: usize| -> usize { if pc < newpc.len() { newpc[pc] } else { w } };
        // A body id is its call-entry label's pc, so compaction shifts it
        // like every other pc. Step 5 below records frame sizes under these
        // ids, and the backends look them up with ids computed on the
        // compacted program — un-shifted ids made every body after the first
        // dropped Nop look up its frame under a pc that is no longer a label
        // (frame size 0: callee locals aliased the caller's).
        for b in ins_body.iter_mut() {
            *b = map(*b);
        }
        // The numeric pcs stored in the program move with the instructions:
        // a weave task's entry (its label's pc, fixed when the weave was
        // lowered) and the init units' entry points. Un-shifted, a weave
        // after the first dropped Nop entered its tasks at the wrong
        // instruction (the JavaScript target started each task segment
        // mid-body and the program died; natively only the GPU fusion was
        // lost).
        for ins in p.ins.iter_mut() {
            if let Ins::Weave(tasks) = &mut ins.op {
                for t in tasks {
                    t.pc = map(t.pc);
                }
            }
        }
        for ipc in p.init_pcs.iter_mut() {
            *ipc = map(*ipc);
        }
        let old_labels = std::mem::take(&mut p.labels);
        for (n, pc) in old_labels { p.labels.insert(n, map(pc)); }
        let old_meta = std::mem::take(&mut p.label_meta);
        for (pc, m) in old_meta { p.label_meta.insert(map(pc), m); }
    }


    if std::env::var("NK_DEBUG_INS").is_ok() {
        for (i, ins) in p.ops().enumerate() {
            eprintln!("[ins {}] b{} {:?}", i, ins_body[i], ins);
        }
    }
    let mut body_slots: HashMap<usize, HashMap<String, usize>> = HashMap::new();
    for (i, ins) in p.ops().enumerate() {
        let body = ins_body[i];
        let slots = body_slots.entry(body).or_default();
        match ins {
            Ins::LocalSet(n) | Ins::LocalGet(n) => {
                if !slots.contains_key(n) {
                    let id = slots.len();
                    slots.insert(n.clone(), id);
                }
            }
            _ => {}
        }
    }

    // Step 5: Record frame sizes and resolve instructions.
    for (&body, slots) in &body_slots {
        let m = p.label_mut(body);
        m.frame = Some(slots.len());
        let mut names: Vec<(String, usize)> = slots.iter().map(|(n, &id)| (n.clone(), id)).collect();
        names.sort_by_key(|(_, id)| *id);
        m.local_names = names.into_iter().map(|(n, _)| n).collect();
    }
    for (i, ins) in p.ins.iter_mut().enumerate() {
        let ins = &mut ins.op;
        let body = ins_body[i];
        match ins {
            Ins::LocalSet(n) => {
                if let Some(&id) = body_slots.get(&body).and_then(|s| s.get(n)) {
                    *ins = Ins::LocalSetI(id);
                }
            }
            Ins::LocalGet(n) => {
                if let Some(&id) = body_slots.get(&body).and_then(|s| s.get(n)) {
                    *ins = Ins::LocalGetI(id);
                }
            }
            _ => {}
        }
    }

    Ok(())
}
