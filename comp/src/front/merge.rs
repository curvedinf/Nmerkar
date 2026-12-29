//! The merge: translation units become one program — instructions offset,
//! labels namespaced under their module, shared declarations unioned, and
//! the scope pass run over the result.

use crate::ast::*;
use crate::front::scope::resolve_locals;
use crate::diag::Diagnostic;
use crate::user_diag;
use std::collections::{BTreeMap, HashMap};

pub fn prefix_task_labels(body: Vec<(u32, Tok)>, prefix: &str) -> Vec<(u32, Tok)> {
    // v16: bare label references are Tok::Ident — prefix the ones naming a
    // label defined in this same task body (a caller-scope name that shares
    // a task-local label's name is a one-name-one-meaning error anyway)
    fn collect_labels(toks: &[(u32, Tok)], out: &mut std::collections::HashSet<String>) {
        for (_, t) in toks {
            match t {
                Tok::LabelDef(n) => {
                    out.insert(n.clone());
                }
                Tok::List(b) | Tok::Dict(b) => collect_labels(b, out),
                Tok::MacroDef(_, mb) => collect_labels(mb, out),
                _ => {}
            }
        }
    }
    fn walk(
        toks: Vec<(u32, Tok)>,
        prefix: &str,
        labels: &std::collections::HashSet<String>,
    ) -> Vec<(u32, Tok)> {
        toks.into_iter()
            .map(|(ln, t)| (ln, match t {
                Tok::LabelDef(n) => Tok::LabelDef(format!("{}{}", prefix, n)),
                // v16: only re-point quotes naming labels defined in this
                // same body — 'recv.method refs and cross-task/shared
                // references pass through untouched
                Tok::Jump(op, l) if labels.contains(l.as_str()) => Tok::Jump(op, format!("{}{}", prefix, l)),
                Tok::Ident(n) if labels.contains(n.as_str()) => Tok::Ident(format!("{}{}", prefix, n)),
                Tok::List(b) => Tok::List(walk(b, prefix, labels)),
                Tok::Dict(b) => Tok::Dict(walk(b, prefix, labels)),
                Tok::MacroDef(n, mb) => Tok::MacroDef(n, walk(mb, prefix, labels)),
                other => other,
            }))
            .collect()
    }
    let mut labels = std::collections::HashSet::new();
    collect_labels(&body, &mut labels);
    walk(body, prefix, &labels)
}

// Merge the per-TU programs into one image; tus[0] is the main TU (pc 0).
// Labels are mangled "<mod>:<name>"; jump/call operands defined in the same TU
// are rewritten to the mangled name, everything else stays a global (PUB) name.
// Variables are always file-local: "<mod>__<name>". IMPORT/EXTERN/USE dedupe.
pub fn merge_tus(tus: Vec<Program>, mods: &[String], init_flags: &[bool]) -> Result<Program, Diagnostic> {
    let mut tu_shared: std::collections::HashSet<String> = std::collections::HashSet::new();
    let mut m = Program {
        ins: Vec::new(),
        file_names: Vec::new(),
        labels: HashMap::new(),
        label_meta: BTreeMap::new(),
        imports: Vec::new(),
        exports: Vec::new(),
        externs: Vec::new(),
        strings: Vec::new(),
        vars: Vec::new(),
        uses: Vec::new(),
        pkg_uses: Vec::new(),
        modname: None,
        pubs: Vec::new(),
        methods: Vec::new(),
        init_pcs: Vec::new(),
        forced_shared: Vec::new(),
        entry_label: None,
        strict_rets: Vec::new(),
        uruk: None, // filled by the uruk plan pass (front/uruk.rs)
    };
    let file_names = mods.to_vec();
    // v16: every variable name visible anywhere (per-TU locals + all TUs'
    // shared declarations), for the 'x-on-a-variable dynamic-call rewrite —
    // cross-TU shared names must resolve from any TU, in any merge order
    let mut all_vars: std::collections::HashSet<String> = std::collections::HashSet::new();
    for (tu, _) in tus.iter().zip(mods.iter()) {
        for ins in tu.ops() {
            let n = match ins {
                Ins::LocalSet(n) | Ins::LocalGet(n) | Ins::IncLocal(n) | Ins::AddLocal(n)
                | Ins::SetV(n) | Ins::GetV(n) => n.clone(),
                _ => continue,
            };
            all_vars.insert(n);
        }
        let tu_first_label = tu.labels.values().copied().min().unwrap_or(tu.ins.len());
        for pc in 0..tu_first_label.min(tu.ins.len()) {
            if let Ins::LocalSet(n) = &tu.ins[pc].op {
                if tu.ins[pc].param_guard.is_none() {
                    all_vars.insert(n.clone());
                    // SPEC "Declaration site": each TU's own top-level prefix
                    // declares shared vars — an init TU publishes cross-thread
                    // state this way. The merged program's single prefix scan
                    // (resolve_locals) sees only the first TU's.
                    tu_shared.insert(n.clone());
                }
            }
        }
    }
    for (tu_idx, (tu, defmod)) in tus.into_iter().zip(mods.iter().cloned()).enumerate() {
        // v16: `save w!` binds a SHARED var (the task labels precede the
        // store, so a plain top-level LocalSet scan would miss it) — the
        // parser records the forced declarations
        for n in &tu.forced_shared {
            tu_shared.insert(n.clone());
        }
        let modname = tu.modname.clone().unwrap_or(defmod);
        let off = m.ins.len();
        if init_flags.get(tu_idx).copied().unwrap_or(false) {
            m.init_pcs.push(off);
        }
        // v14: each TU's own straight-line prefix (before its first label)
        // declares shared vars — in directory mode an init TU's top-level
        // assignment publishes cross-thread state, and it sits after the
        // merged program's first label so the single-prefix scan in
        // resolve_locals would miss it (v16: computed for all TUs in the
        // pre-pass above)
        let str_base = m.strings.len();
        let mut imp_map: Vec<usize> = Vec::new();
        for im in &tu.imports {
            let ix = match m.imports.iter().position(|x| x.name == im.name) {
                Some(i) => i,
                None => {
                    m.imports.push(im.clone());
                    m.imports.len() - 1
                }
            };
            imp_map.push(ix);
        }
        let local = |l: &String| -> String {
            if tu.labels.contains_key(l) {
                format!("{}:{}", modname, l)
            } else {
                l.clone()
            }
        };
        // v16: TU-local positions where the 'x-on-variable rewrite inserts
        // an extra instruction — label pcs after them shift by the count
        let mut call_shifts: Vec<usize> = Vec::new();
        for (li, ins) in tu.ops().enumerate() {
            // v16: 'x where x is a variable (never also a label — the
            // one-name rule) is a dynamic call: load the fn cell, then
            // invoke it with the stack below
            if let Ins::Call(l) = ins {
                if !l.contains(':') && !tu.labels.contains_key(l) && all_vars.contains(l.as_str()) {
                    call_shifts.push(li);
                    m.ins.push(Ins::LocalGet(l.clone()).at(tu.ins[li].line, tu_idx));
                    m.ins.push(Ins::Simple("op_call").at(tu.ins[li].line, tu_idx));
                    continue;
                }
            }
            let op = match ins {
                Ins::PushI(v) => Ins::PushI(*v),
                Ins::PushF(v) => Ins::PushF(*v),
                Ins::PushS(i) => Ins::PushS(i + str_base),
                Ins::PushAddr(l) => {
                    // v16 cross-TU: a label name another TU declares shared
                    // is a collision (the TU-local case errored in parse)
                    if !l.contains(':') && tu_shared.contains(l.as_str()) {
                        return Err(user_diag!(
                            "parse",
                            Some(tu.ins[li].line),
                            "name collision: '{}' is both a label and a shared variable — rename one (a bare read of a label name pushes its callable)",
                            l
                        ));
                    }
                    Ins::PushAddr(local(l))
                }
                Ins::Simple(h) => Ins::Simple(h),
                Ins::Goto(l) => Ins::Goto(local(l)),
                Ins::For => Ins::For,
                Ins::Call(l) => Ins::Call(local(l)),
                Ins::CallExt(ii) => Ins::CallExt(imp_map[*ii]),
                Ins::Ret => Ins::Ret,
                Ins::SetV(v) => Ins::SetV(format!("{}__{}", modname, v)),
                Ins::GetV(v) => Ins::GetV(format!("{}__{}", modname, v)),
                ins @ (Ins::IncLocal(_) | Ins::AddLocal(_) | Ins::IncGlobal(_) | Ins::AddGlobal(_) | Ins::AtomicAdd(_, _) | Ins::Nop
                    | Ins::Strict | Ins::Loose) => ins.clone(),
                Ins::LocalSet(n) => Ins::LocalSet(n.clone()),
                Ins::LocalGet(n) => Ins::LocalGet(n.clone()),
                Ins::LocalSetI(id) => Ins::LocalSetI(*id),
                Ins::LocalGetI(id) => Ins::LocalGetI(*id),
                Ins::Extern(n) => Ins::Extern(n.clone()),
                Ins::Send => Ins::Send,
                Ins::Flush => Ins::Flush,
                Ins::ListStart => Ins::ListStart,
                Ins::DictStart => Ins::DictStart,
                Ins::ListLit => Ins::ListLit,
                Ins::DictLit => Ins::DictLit,
                Ins::Weave(metas) => Ins::Weave(
                    metas
                        .iter()
                        .map(|t| WeaveMeta {
                            name: format!("{}__{}", modname, t.name),
                            pc: t.pc + off,
                            inputs: t.inputs.clone(),
                            count: t.count,
                        })
                        .collect(),
                ),
                Ins::Sys(a) => Ins::Sys(*a),
                Ins::If => Ins::If,
                Ins::IfElse => Ins::IfElse,
                Ins::While => Ins::While,
                Ins::Break => Ins::Break,
                Ins::Cont => Ins::Cont,
            };
            m.ins.push(op.at(tu.ins[li].line, tu_idx));
            m.ins.last_mut().unwrap().param_guard = tu.ins[li].param_guard;
            m.ins.last_mut().unwrap().weave = tu.ins[li].weave.clone();
        }
        let shift_of = |idx: usize| -> usize {
            off + idx + call_shifts.iter().filter(|&&s| s < idx).count()
        };
        for (name, idx) in &tu.labels {
            let at = shift_of(*idx);
            m.labels.insert(format!("{}:{}", modname, name), at);
            let meta = m.label_mut(at);
            if meta.name.is_none() {
                meta.name = Some(name.clone());
            }
            if let Some(line) = tu.line_opt(*idx) {
                meta.line = Some(line);
            }
        }
        // a TU's top-level flow must not fall through into the next TU
        m.ins.push(Ins::Ret.at(0, tu_idx));
        for name in &tu.pubs {
            if m.labels.contains_key(name) {
                let ln = tu.line_opt(tu.labels[name]);
                return Err(user_diag!("parse", ln, "duplicate PUB label {}", name));
            }
            m.labels.insert(name.clone(), shift_of(tu.labels[name]));
            let meta = m.label_mut(shift_of(tu.labels[name]));
            if meta.line.is_none() {
                meta.line = tu.line_opt(tu.labels[name]);
            }
            m.pubs.push(name.clone());
        }
        for (tk, mh, l) in &tu.methods {
            m.methods.push((*tk, *mh, local(l)));
        }
        m.strings.extend(tu.strings.iter().cloned());
        for e in &tu.externs {
            if !m.externs.contains(e) {
                m.externs.push(e.clone());
            }
        }
        for (c, l) in &tu.exports {
            m.exports.push((c.clone(), local(l)));
        }
        m.vars.extend(tu.vars.iter().map(|v| format!("{}__{}", modname, v)));
        for u in &tu.uses {
            if !m.uses.contains(u) {
                m.uses.push(u.clone());
            }
        }
        m.pkg_uses.extend(tu.pkg_uses.iter().cloned());
        // carry entry_label from the first TU only
        if tu_idx == 0 {
            if let Some(el) = &tu.entry_label {
                m.entry_label = Some(format!("{}:{}", modname, el));
            }
        }
        // v13: label params shift with the TU offset (v16: plus any
        // 'x-on-variable rewrite insertions before them); a param bind's
        // guard offset travels on its instruction
        for (pc, tm) in &tu.label_meta {
            if !tm.params.is_empty() {
                m.label_mut(shift_of(*pc)).params = tm.params.clone();
            }
        }
    }
    m.file_names = file_names;
    resolve_locals(&mut m, tu_shared)?;
    // the per-instruction indexes the later passes and both backends read
    super::scope::index(&mut m);
    Ok(m)
}
/// The `merge` pass: build the program from the translation units and
/// resolve which body owns each name.
pub fn run(p: &mut Program, cx: &super::Ctx) -> Result<(), Diagnostic> {
    let tus = cx.take_tus();
    *p = merge_tus(tus, cx.mods(), cx.init_flags())?;
    Ok(())
}
