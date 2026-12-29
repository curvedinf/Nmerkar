//! The arity check: the static stack depth at every label's entry is computed
//! from its invoke sites, so a call that leaves fewer values than the label
//! declares parameters is a compile error (SPEC "Label parameters").

use crate::ast::*;
use crate::parse::helper_effect;
use crate::diag::Diagnostic;
use crate::user_diag;
use std::collections::HashMap;

/// Callback convention for a quoting op: `(total operand pops, addr slots)`.
/// Each slot is `(index from stack top at the op, cells pushed on the
/// callback's entry)`; index 0 is the topmost operand. Conventions are
/// verified against the runtime helpers (`uf_call_addr(..., nargs)` sites in
/// the C prelude) and the structured-control codegen. `op_spawn` runs its
/// body on a fresh Ctx (empty stack): its slot entry is 0 regardless of the
/// caller's depth, encoded here as pushes `-1`.
pub(crate) fn callback_slots(h: &str) -> Option<(i64, &'static [(usize, i64)])> {
    crate::ops::by_helper(h).and_then(|d| d.callback)
}

pub(crate) fn callback_mnem(h: &str) -> &str {
    crate::ops::by_helper(h).and_then(|d| d.callback_name).unwrap_or(h)
}

/// Static entry depth of a label body: the number of cells above the frame
/// base when the body starts, when statically knowable.
///
/// Computed from actual invoke sites (call sites, structured-op callback
/// sites), not from label position — a body entered from two sites with
/// different depths poisons (the checks defer to the runtime backstop).
/// `Known(arity)` remains the fallback for never-referenced call-entry
/// labels (dead code, weave tasks, exports: their entry is the declared
/// parameter window by construction).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum EDepth {
    Unknown,
    Known(i64),
    Poison,
}

fn join_depth(a: EDepth, b: EDepth) -> EDepth {
    match (a, b) {
        (EDepth::Poison, _) | (_, EDepth::Poison) => EDepth::Poison,
        (EDepth::Unknown, x) | (x, EDepth::Unknown) => x,
        (EDepth::Known(x), EDepth::Known(y)) => {
            if x == y { EDepth::Known(x) } else { EDepth::Poison }
        }
    }
}

/// Entry depth per body-entry pc (label entries plus pc 0). `None` = not
/// statically known (poisoned); the arity checks defer to the runtime
/// backstop there.
pub fn label_entry_depths(p: &Program) -> HashMap<usize, Option<i64>> {
    // frame-entry labels: the same classification resolve_locals and codegen
    // use — pc 0, the entry label, CALL targets, weave tasks, exports.
    // Everything else referenced by PushAddr is a continuation sharing its
    // invoker's frame.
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
    let push_targets: std::collections::HashSet<usize> = p
        .ins
        .iter()
        .filter_map(|r| match &r.op {
            Ins::PushAddr(t) => p.labels.get(t.as_str()).copied(),
            _ => None,
        })
        .collect();
    let arity = |pc: usize| -> i64 {
        p.param_count(pc) as i64
    };

    let mut st: HashMap<usize, EDepth> = HashMap::new();
    for &pc in p.labels.values() {
        st.insert(pc, EDepth::Unknown);
    }
    // The runtime jumps from pc 0 to the entry label before executing
    // anything (gen: `if(pc==0) goto L_entry`), so the entry body starts on
    // an empty stack and a top-level prefix before a non-pc-0 entry label is
    // never executed.
    if let Some(el) = &p.entry_label {
        if let Some(&pc) = p.labels.get(el) {
            st.insert(pc, EDepth::Known(0));
        }
    }
    if !p.labels.values().any(|&l| l == 0) {
        let dead_prefix = p
            .entry_label
            .as_deref()
            .and_then(|el| p.labels.get(el))
            .map(|&pc| pc != 0)
            .unwrap_or(false);
        st.insert(
            0,
            if dead_prefix { EDepth::Poison } else { EDepth::Known(0) },
        );
    }

    let max_rounds = (p.labels.len() + 2).min(256);
    for _ in 0..max_rounds {
        let mut cands: HashMap<usize, EDepth> = HashMap::new();
        arity_walk(
            p,
            &|pc| match st.get(&pc) {
                Some(EDepth::Known(d)) => Some(*d),
                _ => None,
            },
            Some(&mut cands),
        )
            .expect("the depth walk reports errors only in check mode");
        let mut changed = false;
        for (pc, cand) in cands {
            let e = st.entry(pc).or_insert(EDepth::Unknown);
            let joined = join_depth(*e, cand);
            if joined != *e {
                *e = joined;
                changed = true;
            }
        }
        if !changed {
            break;
        }
    }
    for (&pc, e) in st.iter_mut() {
        if *e == EDepth::Unknown {
            // Never resolved from a walkable invoke site. A PushAddr-only
            // target consumed by an unclassified op cannot be guessed; other
            // call-entry labels enter exactly their parameter window.
            *e = if push_targets.contains(&pc) && !call_entries.contains(&pc) {
                EDepth::Poison
            } else {
                EDepth::Known(arity(pc))
            };
        }
    }
    st.into_iter()
        .map(|(pc, e)| {
            let v = match e {
                EDepth::Known(d) => Some(d),
                _ => None,
            };
            (pc, v)
        })
        .collect()
}

fn param_names(p: &Program, tp: usize) -> String {
    p.params_of(tp)
        .map(|params| {
            params
                .iter()
                .map(|pr| match pr {
                    Param::Local(n) | Param::Global(n) => n.clone(),
                    Param::Discard => "_!".to_string(),
                })
                .collect::<Vec<_>>()
                .join(" ")
        })
        .unwrap_or_default()
}

fn join_into(sink: &mut Option<&mut HashMap<usize, EDepth>>, pc: usize, v: i64) {
    if let Some(s) = sink.as_deref_mut() {
        let e = s.entry(pc).or_insert(EDepth::Unknown);
        *e = join_depth(*e, EDepth::Known(v));
    }
}

/// Statically-known invoke of a quoted label (a structured op or a callback
/// op): record the callback's entry depth, and in emit mode reject a body
/// that declares more parameters than the callback provides.
#[allow(clippy::too_many_arguments)]
fn process_slots(
    p: &Program,
    shadow: &[Option<String>],
    i: usize,
    d: i64,
    pops: i64,
    slots: &[(usize, i64)],
    what: &str,
    sink: &mut Option<&mut HashMap<usize, EDepth>>,
) -> Result<(), Diagnostic> {
    for &(slot, pushes) in slots {
        let cell = shadow.get(shadow.len().saturating_sub(1 + slot));
        if let Some(Some(t)) = cell {
            if let Some(&tp) = p.labels.get(t.as_str()) {
                let arity = p.param_count(tp) as i64;
                let entry = if pushes < 0 { 0 } else { d - pops + pushes };
                join_into(sink, tp, entry);
                if sink.is_none() && entry < arity {
                    return Err(user_diag!(
                        "parse",
                        Some(p.ins[i].line),
                        "label '{}' declares {} parameter(s) ({}) but the `{}` callback provides only {} value(s) (missing {}) — structured ops pass their values implicitly; provide all arguments or declare fewer bindings",
                        t, arity, param_names(p, tp), what, entry, arity - entry
                    ));
                }
            }
        }
    }

    Ok(())
}

/// The shared static-stack walk over all instruction bodies. In collect mode
/// (`sink` Some) it records entry-depth candidates for invoked labels and
/// emits no diagnostics; in emit mode (`sink` None) entry depths are final
/// and every statically known under-supplied invoke site (call or callback)
/// is a compile error. `shadow` tracks PushAddr provenance per stack cell so
/// quoting ops can be associated with the labels they invoke.
fn arity_walk(
    p: &Program,
    entry_of: &dyn Fn(usize) -> Option<i64>,
    mut sink: Option<&mut HashMap<usize, EDepth>>,
) -> Result<(), Diagnostic> {
    let mut depth: Option<i64> = Some(0);
    let mut shadow: Vec<Option<String>> = Vec::new();
    let mut list_marks: Vec<(i64, usize)> = Vec::new(); // (depth, shadow len)
    for (i, ins) in p.ops().enumerate() {
        // label boundary: a new body begins (params are the incoming cells)
        let is_label_entry = p.labels.values().any(|&lpc| lpc == i) || i == 0;
        if is_label_entry {
            depth = entry_of(i);
            shadow.clear();
            list_marks.clear();
        }
        match ins {
            Ins::PushI(_) | Ins::PushF(_) | Ins::PushS(_) => {
                depth = depth.map(|d| d + 1);
                shadow.push(None);
            }
            Ins::PushAddr(t) => {
                depth = depth.map(|d| d + 1);
                shadow.push(Some(t.clone()));
            }
            Ins::Simple(h) => {
                if p.ins[i].param_guard.is_some() {
                    // guarded param pop at body start: consumes one arg cell
                    depth = depth.map(|d| d - 1);
                    shadow.pop();
                } else if let Some((pops, slots)) = callback_slots(h) {
                    if let Some(d) = depth {
                        process_slots(p, &shadow, i, d, pops, slots, callback_mnem(h), &mut sink)?;
                    }
                    match helper_effect(h) {
                        Some((po, pu)) => {
                            depth = depth.map(|d| d - po + pu);
                            for _ in 0..po.max(0) as usize {
                                shadow.pop();
                            }
                            for _ in 0..pu.max(0) as usize {
                                shadow.push(None);
                            }
                        }
                        None => {
                            depth = None;
                            shadow.clear();
                        }
                    }
                } else {
                    let eff = helper_effect(h);
                    depth = match (depth, eff) {
                        (Some(d), Some((pops, pushes))) => Some(d - pops + pushes),
                        _ => None,
                    };
                    match (eff, depth) {
                        (Some((pops, pushes)), Some(_)) => {
                            for _ in 0..pops.max(0) as usize {
                                shadow.pop();
                            }
                            for _ in 0..pushes.max(0) as usize {
                                shadow.push(None);
                            }
                        }
                        _ => shadow.clear(),
                    }
                }
            }
            Ins::Call(l) => {
                match p.labels.get(l.as_str()).copied() {
                    Some(tp) => {
                        let arity = p.param_count(tp);
                        if let Some(d) = depth {
                            if sink.is_none() && d < arity as i64 {
                                let missing = arity as i64 - if d > 0 { d } else { 0 };
                                return Err(user_diag!(
                                    "parse",
                                    Some(p.ins[i].line),
                                    "label '{}' declares {} parameter(s) ({}) but the call site leaves only {} value(s) on the stack (missing {}) — missing arguments are no longer filled with null; provide all arguments or declare fewer bindings",
                                    l, arity, param_names(p, tp), d, missing
                                ));
                            }
                            join_into(&mut sink, tp, d);
                            depth = Some(d - arity as i64 + 1);
                            for _ in 0..(arity as i64).clamp(0, shadow.len() as i64) as usize {
                                shadow.pop();
                            }
                            shadow.push(None);
                        } else {
                            depth = None;
                        }
                    }
                    None => {
                        depth = None;
                        shadow.clear();
                    }
                }
            }
            Ins::CallExt(ii) => {
                let im = &p.imports[*ii];
                if im.params.iter().any(|x| x == "...") || im.ret == "..." {
                    depth = None;
                    shadow.clear();
                } else {
                    let n = im.params.len() as i64;
                    depth = depth.map(|d| d - n + if im.ret == "void" { 0 } else { 1 });
                    for _ in 0..n.max(0) as usize {
                        shadow.pop();
                    }
                    if im.ret != "void" {
                        shadow.push(None);
                    }
                }
            }
            Ins::For => {
                if let Some(d) = depth {
                    process_slots(p, &shadow, i, d, 2, &[(0, 1)], "for", &mut sink)?;
                }
                depth = depth.map(|d| d - 2);
                shadow.pop();
                shadow.pop();
            }
            Ins::While => {
                if let Some(d) = depth {
                    process_slots(p, &shadow, i, d, 2, &[(0, 0), (1, 0)], "while", &mut sink)?;
                }
                depth = depth.map(|d| d - 2);
                shadow.pop();
                shadow.pop();
            }
            Ins::If => {
                if let Some(d) = depth {
                    process_slots(p, &shadow, i, d, 2, &[(0, 0)], "if", &mut sink)?;
                }
                depth = depth.map(|d| d - 2);
                shadow.pop();
                shadow.pop();
            }
            Ins::IfElse => {
                if let Some(d) = depth {
                    process_slots(p, &shadow, i, d, 3, &[(0, 0), (1, 0)], "if_else", &mut sink)?;
                }
                depth = depth.map(|d| d - 3);
                shadow.pop();
                shadow.pop();
                shadow.pop();
            }
            Ins::Sys(n) => {
                depth = depth.map(|d| d - *n as i64 - 1 + 1);
                for _ in 0..(*n as usize).saturating_add(1) {
                    shadow.pop();
                }
                shadow.push(None);
            }
            Ins::Send => {
                depth = depth.map(|d| d - 2);
                shadow.pop();
                shadow.pop();
            }
            Ins::ListStart | Ins::DictStart => {
                if let Some(d) = depth {
                    list_marks.push((d, shadow.len()));
                } else {
                    list_marks.push((-1, 0));
                }
            }
            Ins::ListLit | Ins::DictLit => {
                match (list_marks.pop(), depth) {
                    (Some((-1, _)), _) => {
                        depth = None;
                        shadow.clear();
                    }
                    (Some((m, sl)), _) => {
                        depth = Some(m + 1);
                        shadow.truncate(sl);
                        shadow.push(None);
                    }
                    (None, _) => {} // malformed; leave as-is
                };
            }
            Ins::Strict | Ins::Loose => {
                // compile-time strictness markers: v → v, no stack effect
            }
            Ins::Ret => {
                // body ends; the next label entry resets depth
                depth = None;
                shadow.clear();
            }
            Ins::Break | Ins::Cont | Ins::Weave(_) | Ins::Extern(_) | Ins::Flush => {
                depth = None;
                shadow.clear();
            }
            Ins::Goto(l) => {
                if let (Some(d), Some(&tp)) = (depth, p.labels.get(l.as_str())) {
                    join_into(&mut sink, tp, d);
                }
                depth = None;
                shadow.clear();
            }
            Ins::SetV(_) | Ins::GetV(_) | Ins::LocalSet(_) | Ins::LocalGet(_) | Ins::AtomicAdd(_, _) | Ins::Nop
            | Ins::IncLocal(_) | Ins::AddLocal(_) | Ins::IncGlobal(_) | Ins::AddGlobal(_)
            | Ins::LocalSetI(_) | Ins::LocalGetI(_) => {
                if p.ins[i].param_guard.is_some() {
                    depth = depth.map(|d| d - 1);
                    shadow.pop();
                } else {
                    let net = match ins {
                        Ins::SetV(_) | Ins::LocalSet(_) | Ins::LocalSetI(_) => 0, // pass-through
                        _ => 1,
                    };
                    depth = depth.map(|d| d + net);
                    if net == 1 {
                        shadow.push(None);
                    }
                }
            }
        }
    }

    Ok(())
}

/// Post-merge pass: at every statically known invoke site (`_call` and
/// structured-op callbacks), verify the stack depth covers the callee's
/// declared arity. Unknown (poisoned) depths defer to the runtime backstop.
/// Missing arguments are a compile error (null-fill removed).
pub fn check_label_arity(p: &Program) -> Result<(), Diagnostic> {
    let entries = label_entry_depths(p);
    arity_walk(p, &|pc| entries.get(&pc).copied().flatten(), None)
}
/// The `arity` pass: at every statically known invoke site, the stack must
/// cover the callee's declared arity.
pub fn run(p: &mut Program, _cx: &super::Ctx) -> Result<(), Diagnostic> {
    check_label_arity(p)
}

// ---------------- the runtime parameter guard's die text ----------------
// Shared by both backends: the C target emits it inside die("…"), the
// JavaScript target as the message string. The guarded pops stand in for the
// null-fill that strict arity removed (v13.1), so a bind that finds no value
// names the label, its declared arity and the missing parameter.

/// The guarded parameter pop at instruction `pc` as (label name, declared
/// arity, parameter name).
fn guarded_param(p: &Program, pc: usize) -> Option<(String, usize, String)> {
    let off = p.ins.get(pc).and_then(|r| r.param_guard)?;
    // the bind belongs to the nearest preceding label that declares params
    let mut best_lpc = None;
    for (lpc, _) in p.labels_with_params() {
        if lpc <= pc && best_lpc.map_or(true, |b: usize| lpc > b) {
            best_lpc = Some(lpc);
        }
    }
    let lpc = best_lpc?;
    let params = p.params_of(lpc)?;
    // v16.1 receiver-first methods emit [params[0], params[1..].rev()], so
    // the guard offset (arity-1-k at emission position k) maps to a
    // different declared index than the full-reverse order ordinary labels
    // use: position 0 is the receiver (params[0]), position k>=1 binds
    // params[arity-k].
    let is_method = p
        .methods
        .iter()
        .any(|(_, _, l)| p.labels.get(l).map_or(false, |&m| m == lpc));
    let idx = if is_method {
        if off + 1 >= params.len() {
            0
        } else {
            off + 1
        }
    } else {
        off
    };
    let name = params.get(idx).map(|pr| match pr {
        Param::Local(n) | Param::Global(n) => n.clone(),
        Param::Discard => "_!".to_string(),
    })?;
    // a pc can carry several names (a `pub` label also answers to its bare
    // name; alias twins share one): name the first in (pc, name) order, as
    // every emitted label table does — a hash-map's first hit would put
    // run-to-run order into the emitted die text
    let label = p.labels.iter().filter(|(_, &v)| v == lpc).map(|(k, _)| k).min()?.clone();
    Some((label, params.len(), name))
}

/// The die text for a guarded parameter pop at instruction `pc` that finds
/// no value, or the fallback when the bind cannot be attributed to a label.
pub fn guard_die_text(p: &Program, pc: usize) -> String {
    match guarded_param(p, pc) {
        Some((label, arity, name)) => format!(
            "label '{}': missing parameter '{}' ({} parameter(s) declared, fewer present at runtime \u{2014} null-fill was removed; check the call/callback leaves {} value(s) below the invocation)",
            label, name, arity, arity
        ),
        None => "missing label parameter at runtime \u{2014} null-fill was removed".to_string(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // A pc can carry several names — a `pub` label also answers to its bare
    // name — and the die text baked into the emitted code names exactly one
    // of them: the first in (pc, name) order, whatever the hash-map order.
    #[test]
    fn guard_die_text_names_the_label_deterministically() {
        let mut p = Program::empty();
        p.ins.push(Ins::LocalSet("x".to_string()).into());
        p.ins[0].param_guard = Some(0);
        p.label_mut(0).params = vec![Param::Local("x".to_string())];
        for name in ["zlib:sq", "sq", "alias:sq"] {
            p.labels.insert(name.to_string(), 0);
        }
        assert_eq!(
            guard_die_text(&p, 0),
            "label 'alias:sq': missing parameter 'x' (1 parameter(s) declared, fewer present at runtime \u{2014} null-fill was removed; check the call/callback leaves 1 value(s) below the invocation)"
        );
    }

    // a bind that cannot be attributed to a label gets the fallback text
    #[test]
    fn guard_die_text_falls_back_without_a_label() {
        let mut p = Program::empty();
        p.ins.push(Ins::LocalSet("x".to_string()).into());
        assert_eq!(guard_die_text(&p, 0), "missing label parameter at runtime \u{2014} null-fill was removed");
        p.ins[0].param_guard = Some(0);
        assert_eq!(guard_die_text(&p, 0), "missing label parameter at runtime \u{2014} null-fill was removed");
    }
}
