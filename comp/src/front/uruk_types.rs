//! Static scalar contracts for Uruk label boundaries.
//!
//! This is deliberately a small abstract interpreter, not a second type
//! system.  It records only facts the source and the existing operation
//! registry establish.  Unknown values stay unknown; the native host still
//! validates those at runtime.  The analysis runs after strictness markers
//! have been erased, so it can also be reused for saved-Weave edges.

use crate::ast::*;
use crate::parse::helper_effect;
use super::strict::fmt_site_effect;
use std::collections::{HashMap, HashSet};

#[derive(Clone, Debug)]
struct T {
    ty: String,
    min: Option<i64>,
    max: Option<i64>,
    len_min: Option<i64>,
    len_max: Option<i64>,
    imm: Option<i64>,
    text: Option<String>,
    /// Declared parameter index when this value came directly from one.
    param: Option<usize>,
    /// Callable label carried by a function value or an `on` target.
    callable: Option<String>,
    /// Element types of a list literal, when all elements are known.
    items: Vec<T>,
}

fn unknown() -> T {
    T { ty: "unknown".into(), min: None, max: None, len_min: None, len_max: None, imm: None, text: None, param: None, callable: None, items: Vec::new() }
}
fn scalar(ty: &str) -> T {
    let mut t = unknown();
    t.ty = ty.into();
    t
}
fn integer(v: i64) -> T {
    let mut t = scalar("int");
    t.min = Some(v);
    t.max = Some(v);
    t.imm = Some(v);
    t
}
fn string(text: Option<String>) -> T {
    let mut t = scalar("str");
    t.text = text;
    t
}
fn list(len: Option<usize>) -> T {
    let mut t = scalar("list");
    t.len_min = len.map(|n| n as i64);
    t.len_max = len.map(|n| n as i64);
    t
}
fn merge(a: &T, b: &T) -> T {
    if a.ty != b.ty { return unknown(); }
    let mut out = a.clone();
    out.min = match (a.min, b.min) { (Some(x), Some(y)) => Some(x.min(y)), _ => None };
    out.max = match (a.max, b.max) { (Some(x), Some(y)) => Some(x.max(y)), _ => None };
    out.len_min = match (a.len_min, b.len_min) { (Some(x), Some(y)) => Some(x.min(y)), _ => None };
    out.len_max = match (a.len_max, b.len_max) { (Some(x), Some(y)) => Some(x.max(y)), _ => None };
    if a.imm != b.imm { out.imm = None; }
    if a.text != b.text { out.text = None; }
    if a.param != b.param { out.param = None; }
    out.callable = if a.callable == b.callable { a.callable.clone() } else { None };
    out.items = if a.items.len() == b.items.len() {
        a.items.iter().zip(&b.items).map(|(x, y)| merge(x, y)).collect()
    } else {
        Vec::new()
    };
    out
}
fn merge_flow(old: &T, new: &T) -> T {
    // A new unknown invalidates a previously inferred fact; a later known
    // result may recover it on the next fixed-point iteration.
    if new.ty == "unknown" { unknown() }
    else if old.ty == "unknown" { new.clone() }
    else { merge(old, new) }
}
fn merge_requirement(old: &T, new: &T) -> T {
    if old.ty == "unknown" { return new.clone(); }
    if new.ty == "unknown" { return old.clone(); }
    // `any` is a proven polymorphic contract, not missing information.
    // Keep a concrete requirement when the other side has one.
    if old.ty == "any" { return new.clone(); }
    if new.ty == "any" { return old.clone(); }
    if old.ty == new.ty { return old.clone(); }
    if old.ty == "number" && new.ty == "int" { return new.clone(); }
    if new.ty == "number" && old.ty == "int" { return old.clone(); }
    scalar("conflict")
}
fn require_param(
    required: &mut HashMap<String, Vec<T>>,
    label: &str,
    ops: &[T],
    index: usize,
    ty: &str,
) {
    let Some(param) = ops.get(index).and_then(|v| v.param) else { return; };
    let values = required.entry(label.to_string()).or_default();
    values.resize(values.len().max(param + 1), unknown());
    let mut wanted = scalar(ty);
    wanted.param = Some(param);
    values[param] = merge_requirement(&values[param], &wanted);
}

fn unseen() -> T {
    let mut value = unknown();
    value.ty = "unseen".into();
    value
}
fn seed_param(param_vals: &mut HashMap<String, Vec<T>>, label: &str, index: usize, value: T) {
    let values = param_vals.entry(label.to_string()).or_default();
    if values.len() <= index { values.resize(index + 1, unseen()); }
    let old = values[index].clone();
    values[index] = if old.ty == "unseen" {
        value
    } else if old.ty == "unknown" || value.ty == "unknown" {
        unknown()
    } else {
        merge(&old, &value)
    };
}

fn merge_requirement_vec(old: &mut Vec<T>, new: &[T]) {
    old.resize(old.len().max(new.len()), unknown());
    for (index, value) in new.iter().enumerate() {
        old[index] = merge_requirement(&old[index], value);
    }
}

fn mark_used(values: &[T], used: &mut HashSet<usize>) {
    for value in values {
        if let Some(param) = value.param { used.insert(param); }
    }
}

fn bounded_i128(v: i128) -> Option<i64> {
    if v < i64::MIN as i128 || v > i64::MAX as i128 { None } else { Some(v as i64) }
}
fn arithmetic(op: &str, a: &T, b: &T) -> T {
    if op == "add" && a.ty == "str" && b.ty == "str" { return string(None); }
    let numeric = |ty: &str| matches!(ty, "int" | "float" | "number");
    let ty = if a.ty == "float" || b.ty == "float" {
        "float"
    } else if a.ty == "int" && b.ty == "int" {
        "int"
    } else if numeric(&a.ty) && numeric(&b.ty) {
        "number"
    } else {
        return unknown();
    };
    let mut out = scalar(ty);
    if ty != "int" { return out; }
    let (Some(amin), Some(amax), Some(bmin), Some(bmax)) = (a.min, a.max, b.min, b.max) else { return out; };
    let vals: Vec<i128> = match op {
        "add" => vec![amin as i128 + bmin as i128, amin as i128 + bmax as i128, amax as i128 + bmin as i128, amax as i128 + bmax as i128],
        "sub" => vec![amin as i128 - bmin as i128, amin as i128 - bmax as i128, amax as i128 - bmin as i128, amax as i128 - bmax as i128],
        "mul" => vec![amin as i128 * bmin as i128, amin as i128 * bmax as i128, amax as i128 * bmin as i128, amax as i128 * bmax as i128],
        _ => return out,
    };
    out.min = vals.iter().copied().map(bounded_i128).collect::<Option<Vec<_>>>().and_then(|v| v.into_iter().min());
    out.max = vals.iter().copied().map(bounded_i128).collect::<Option<Vec<_>>>().and_then(|v| v.into_iter().max());
    out
}
fn comparison() -> T {
    let mut t = scalar("int");
    t.min = Some(0);
    t.max = Some(1);
    t
}
fn cast_type(id: Option<i64>) -> T {
    match id {
        Some(0) => scalar("int"),
        Some(1) => scalar("float"),
        Some(2) => scalar("ptr"),
        Some(3) => scalar("byte"),
        Some(9) => scalar("str"),
        Some(21) => scalar("bool"),
        _ => unknown(),
    }
}

fn name_at(p: &Program, pc: usize) -> Option<String> {
    let mut found = None;
    for (name, &at) in &p.labels {
        if at != pc { continue; }
        if !name.rsplit(':').next().map_or(false, |s| s.starts_with("__")) {
            return Some(name.clone());
        }
        if found.is_none() { found = Some(name.clone()); }
    }
    found
}

fn task_label(p: &Program, task: &WeaveMeta) -> Option<(String, usize)> {
    p.labels.iter().find(|(name, _)| {
        let bare = name.rsplit(':').next().unwrap_or(name);
        bare == task.name && !bare.starts_with("__")
    }).map(|(name, &pc)| (name.clone(), pc))
}
fn task_label_name(p: &Program, task: &WeaveMeta) -> Option<String> {
    task_label(p, task).map(|(name, _)| name)
}
fn task_entry_pc(p: &Program, task: &WeaveMeta) -> Option<usize> {
    task_label(p, task).map(|(_, pc)| pc)
}

/// A translation unit's terminating `ret` is appended by `front::merge` after
/// all of its labels. It is not an instruction in the last label's body. Stop
/// there as well as at the next label, otherwise a fn-cell-only final label
/// absorbs the main flow's empty return and loses its actual result schema.
fn inference_end(p: &Program, pc: usize, next_label: usize) -> usize {
    let mut end = next_label;
    for i in pc + 1..p.ins.len() {
        if i >= end { break; }
        let boundary = matches!(p.ins[i].op, Ins::Ret)
            && p.ins[i].line == 0
            && (i + 1 == p.ins.len() || p.ins[i + 1].file != p.ins[i].file);
        if boundary {
            end = i;
            break;
        }
    }
    end
}

fn saved_weave_name(p: &Program, at: usize) -> Option<String> {
    let end = (at + 32).min(p.ins.len());
    for i in at + 1..end {
        if p.ins[i].weave.is_some() || matches!(&p.ins[i].op, Ins::Weave(_) | Ins::Ret) { break; }
        match &p.ins[i].op {
            Ins::SetV(name) | Ins::LocalSet(name) => return Some(name.clone()),
            Ins::LocalSetI(slot) => {
                return p.local_names_of(p.ins[i].body)
                    .and_then(|names| names.get(*slot)).cloned();
            }
            _ => {}
        }
    }
    None
}

fn job_weave_name(p: &Program, at: usize) -> Option<String> {
    let mut i = at;
    for _ in 0..8 {
        if i == 0 { return None; }
        i -= 1;
        match &p.ins[i].op {
            Ins::Simple(h) if *h == "op_uruk_on" => continue,
            Ins::PushS(_) | Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => continue,
            Ins::GetV(name) | Ins::LocalGet(name) => return Some(name.clone()),
            Ins::LocalGetI(slot) => {
                return p.local_names_of(p.ins[i].body)
                    .and_then(|names| names.get(*slot)).cloned();
            }
            _ => return None,
        }
    }
    None
}

fn list_element(value: &T) -> T {
    let mut items = value.items.iter();
    let Some(first) = items.next() else { return unknown(); };
    items.fold(first.clone(), |old, item| merge(&old, item))
}

fn seed_input(values: &mut HashMap<String, T>, label: &str, value: T) {
    let old = values.get(label).cloned();
    let merged = match old {
        None => value,
        Some(old) if old.ty == "unknown" || value.ty == "unknown" => unknown(),
        Some(old) => merge(&old, &value),
    };
    values.insert(label.to_string(), merged);
}

fn worker_sites(p: &Program) -> Vec<(String, String)> {
    let mut out = Vec::new();
    for i in 0..p.ins.len() {
        if !matches!(&p.ins[i].op, Ins::Simple(h) if *h == "op_uruk_worker") { continue; }
        let mut callable = None;
        let mut name = None;
        let mut j = i;
        while j > 0 && callable.is_none() {
            j -= 1;
            if let Ins::PushAddr(label) = &p.ins[j].op { callable = Some(label.clone()); }
        }
        if callable.is_some() {
            let mut k = j;
            while k > 0 {
                k -= 1;
                if let Ins::PushS(si) = &p.ins[k].op {
                    name = p.strings.get(*si).cloned();
                    break;
                }
                if !matches!(&p.ins[k].op, Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop) { break; }
            }
        }
        if let (Some(name), Some(label)) = (name, callable) { out.push((name, label)); }
    }
    out
}

fn infer_one(
    p: &Program,
    start: usize,
    end: usize,
    task_n: Option<usize>,
    label: &str,
    param_vals: &mut HashMap<String, Vec<T>>,
    label_results: &HashMap<String, T>,
    worker_results: &HashMap<String, T>,
    worker_required: &HashMap<String, Vec<T>>,
    required: &mut HashMap<String, Vec<T>>,
    models: &HashMap<String, Vec<(String, String)>>,
    used_params: &mut HashSet<usize>,
    job_tasks: &HashMap<usize, Vec<(String, bool)>>,
    input_vals: &mut HashMap<String, T>,
) -> T {
    let n = task_n.unwrap_or_else(|| p.param_count(start));
    let mut params = param_vals.get(label).cloned().unwrap_or_default();
    params.resize(n, unknown());
    if let Some(requirements) = required.get(label).cloned() {
        for (index, requirement) in requirements.iter().enumerate() {
            if requirement.ty == "unknown" { continue; }
            if index >= params.len() { params.resize(index + 1, unknown()); }
            if params[index].ty == "unknown" { params[index] = requirement.clone(); }
        }
    }
    for (index, value) in params.iter_mut().enumerate() { value.param = Some(index); }
    let mut stack = params;
    let mut locals: HashMap<usize, T> = HashMap::new();
    let mut local_params: HashMap<usize, usize> = HashMap::new();
    let mut named_locals: HashMap<String, T> = HashMap::new();
    let mut named_params: HashMap<String, usize> = HashMap::new();
    let mut shared: HashMap<String, T> = HashMap::new();
    let mut marks: Vec<usize> = Vec::new();
    let mut result: Option<T> = None;
    let mut poisoned = false;

    for i in start..end {
        match p.ins[i].op.clone() {
            Ins::PushI(v) => stack.push(integer(v)),
            Ins::PushF(_) => stack.push(scalar("float")),
            Ins::PushS(si) => stack.push(string(p.strings.get(si).cloned())),
            Ins::PushAddr(label) => {
                let mut value = scalar("fn");
                value.callable = Some(label.clone());
                stack.push(value);
            }
            Ins::Strict | Ins::Loose | Ins::Flush | Ins::Nop => {}
            Ins::LocalSetI(slot) => {
                let value = if p.ins[i].param_guard.is_some() { stack.pop() } else { stack.last().cloned() };
                if let Some(param) = value.as_ref().and_then(|v| v.param) { local_params.insert(slot, param); }
                locals.insert(slot, value.unwrap_or_else(unknown));
            }
            Ins::LocalGetI(slot) => {
                let mut value = locals.get(&slot).cloned().unwrap_or_else(unknown);
                if let Some(param) = local_params.get(&slot) { value.param = Some(*param); }
                stack.push(value);
            }
            Ins::LocalSet(name) => {
                let value = if p.ins[i].param_guard.is_some() { stack.pop() } else { stack.last().cloned() };
                if let Some(param) = value.as_ref().and_then(|v| v.param) { named_params.insert(name.clone(), param); }
                named_locals.insert(name, value.unwrap_or_else(unknown));
            }
            Ins::LocalGet(name) => {
                let mut value = named_locals.get(&name).cloned().unwrap_or_else(unknown);
                if let Some(param) = named_params.get(&name) { value.param = Some(*param); }
                stack.push(value);
            }
            Ins::SetV(name) => {
                if let Some(top) = stack.last() {
                    mark_used(std::slice::from_ref(top), used_params);
                    shared.insert(name, top.clone());
                }
            }
            Ins::GetV(name) => stack.push(shared.get(&name).cloned().unwrap_or_else(unknown)),
            Ins::AtomicAdd(name, inc) => {
                if !inc { stack.pop(); }
                shared.insert(name, scalar("int"));
                stack.push(scalar("int"));
            }
            Ins::ListStart | Ins::DictStart => marks.push(stack.len()),
            Ins::ListLit | Ins::DictLit => {
                let is_list = matches!(&p.ins[i].op, Ins::ListLit);
                let at = marks.pop().unwrap_or(0);
                if stack.len() < at { poisoned = true; stack.clear(); continue; }
                let elems = stack.split_off(at);
                mark_used(&elems, used_params);
                let count = elems.len();
                if is_list {
                    let mut value = list(Some(count));
                    value.items = elems;
                    stack.push(value);
                } else {
                    stack.push(scalar("dict"));
                }
            }
            Ins::Simple(h) => {
                if h == "op_call" {
                    let target = stack.last().and_then(|value| value.callable.clone());
                    let Some(target) = target else { poisoned = true; stack.clear(); continue; };
                    let Some(&pc) = p.labels.get(&target) else { poisoned = true; stack.clear(); continue; };
                    let arity = p.param_count(pc);
                    if stack.len() < arity + 1 { poisoned = true; stack.clear(); continue; }
                    let at = stack.len() - (arity + 1);
                    mark_used(&stack[at..], used_params);
                    stack.truncate(at);
                    stack.push(label_results.get(&target).cloned().unwrap_or_else(unknown));
                    continue;
                }
                let eff = if h == "op_fmt" {
                    fmt_site_effect(p, i)
                } else if h == "op_uruk_show" {
                    // `push-source-name` adds the public name above the value;
                    // both are consumed by the operation.
                    Some((2, 0))
                } else {
                    helper_effect(h)
                };
                let Some((pops, pushes)) = eff else { poisoned = true; stack.clear(); continue; };
                if stack.len() < pops as usize { poisoned = true; stack.clear(); continue; }
                let ops = stack.split_off(stack.len() - pops as usize);
                mark_used(&ops, used_params);
                // Record the operand types required by the operation.  The
                // origin bit on a parameter lets these requirements flow
                // back through local bindings and saved-Weave edges.
                match h {
                    "op_add" | "op_sub" | "op_mul" | "op_div" | "op_rem" | "op_pow" => {
                        let string_add = h == "op_add" && ops.len() == 2 && ops[0].ty == "str" && ops[1].ty == "str";
                        if !string_add {
                            for index in 0..ops.len().min(2) { require_param(required, label, &ops, index, "number"); }
                        }
                    }
                    "op_split" => {
                        require_param(required, label, &ops, 0, "str");
                        require_param(required, label, &ops, 1, "str");
                    }
                    "op_slice" => {
                        require_param(required, label, &ops, 1, "int");
                        require_param(required, label, &ops, 2, "int");
                    }
                    "op_fmt" => {
                        if let Some(index) = ops.len().checked_sub(1) { require_param(required, label, &ops, index, "str"); }
                    }
                    "op_uruk_read" if ops.len() == 2 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            if op.contains('.') {
                                require_param(required, label, &ops, 0, "int");
                            } else if let Some(wanted) = worker_required.get(op).and_then(|v| v.first()) {
                                if wanted.ty != "unknown" {
                                    require_param(required, label, &ops, 0, &wanted.ty);
                                }
                            }
                        }
                    }
                    "op_uruk_urfield" if ops.len() == 2 => {
                        require_param(required, label, &ops, 0, "int");
                    }
                    "op_uruk_urinvoke" if ops.len() == 2 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            if let Some(wanted) = worker_required.get(op).and_then(|v| v.first()) {
                                if wanted.ty != "unknown" {
                                    require_param(required, label, &ops, 0, &wanted.ty);
                                }
                            }
                        }
                    }
                    "op_uruk_write" if ops.len() == 3 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            if let Some((model, field)) = op.split_once('.') {
                                if let Some((_, ty)) = models.get(model).and_then(|fields| fields.iter().find(|(name, _)| name == field)) {
                                    require_param(required, label, &ops, 2, ty);
                                }
                            }
                        }
                    }
                    _ => {}
                }
                let mut out = unknown();
                match h {
                    "op_uruk_read" if ops.len() == 2 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            if let Some((model, field)) = op.split_once('.') {
                                out = models.get(model).and_then(|fields| fields.iter().find(|(name, _)| name == field).map(|(_, ty)| scalar(ty))).unwrap_or_else(unknown);
                            } else {
                                out = worker_results.get(op).cloned().unwrap_or_else(unknown);
                            }
                        }
                    }
                    "op_uruk_urfield" if ops.len() == 2 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            if let Some((model, field)) = op.split_once('.') {
                                out = models.get(model).and_then(|fields| fields.iter().find(|(name, _)| name == field).map(|(_, ty)| {
                                    if ty.starts_with("ref:") { scalar("int") } else { scalar(ty) }
                                })).unwrap_or_else(unknown);
                            }
                        }
                    }
                    "op_uruk_urinvoke" if ops.len() == 2 => {
                        if let Some(op) = ops[1].text.as_deref() {
                            out = worker_results.get(op).cloned().unwrap_or_else(unknown);
                        }
                    }
                    "op_uruk_urfields" if ops.len() == 1 => out = list(None),
                    "op_uruk_input" => out = input_vals.get(label).cloned().unwrap_or_else(unknown),
                    "op_uruk_result" => out = unknown(),
                    "op_uruk_status" | "op_uruk_cancel" => out = scalar("str"),
                    "op_uruk_events" => out = list(None),
                    "op_uruk_on" if ops.len() == 2 => {
                        let mut target = scalar("dict");
                        target.callable = ops[0].callable.clone();
                        out = target;
                    }
                    "op_uruk_job" if ops.len() == 2 => {
                        if let Some(target) = ops[1].callable.clone() {
                            seed_input(input_vals, &target, ops[0].clone());
                            let n = p.labels.get(&target).map(|pc| p.param_count(*pc)).unwrap_or(0);
                            for i in 0..n {
                                let value = if ops[0].items.len() == n {
                                    ops[0].items[i].clone()
                                } else if n == 1 && !ops[0].items.is_empty() {
                                    ops[0].items[0].clone()
                                } else if n == 1 {
                                    ops[0].clone()
                                } else {
                                    unknown()
                                };
                                seed_param(param_vals, &target, i, value);
                            }
                        }
                        if let Some(tasks) = job_tasks.get(&i) {
                            for (task_label, fanout) in tasks {
                                let value = if *fanout { list_element(&ops[0]) } else { ops[0].clone() };
                                seed_input(input_vals, task_label, value);
                            }
                        }
                        out = scalar("dict");
                    }
                    "op_uruk_me" => out = scalar("dict"),
                    "op_uruk_html" => out = scalar("str"),
                    "op_uruk_serve" => out = scalar("int"),
                    "op_get" if ops.len() == 2 => {
                        let index = ops[1].imm.and_then(|value| usize::try_from(value).ok());
                        out = index.and_then(|index| ops[0].items.get(index)).cloned().unwrap_or_else(unknown);
                    }
                    "op_len" => {
                        out = scalar("int");
                        out.min = Some(ops.first().and_then(|v| v.len_min).unwrap_or(0));
                        out.max = Some(ops.first().and_then(|v| v.len_max).unwrap_or(2_147_483_647));
                    }
                    "op_split" => {
                        out = list(None);
                        out.len_min = Some(1); // a literal split always has at least one piece
                    }
                    "op_slice" => out = ops.first().cloned().unwrap_or_else(unknown),
                    "op_cat" => {
                        if ops.len() == 2 && ops[0].ty == "str" && ops[1].ty == "str" { out = scalar("str"); }
                        else if ops.len() == 2 && ops[0].ty == "list" && ops[1].ty == "list" { out = list(None); }
                    }
                    "op_add" | "op_sub" | "op_mul" | "op_div" | "op_rem" | "op_pow" => {
                        let a = ops.first().cloned().unwrap_or_else(unknown);
                        let b = ops.get(1).cloned().unwrap_or_else(unknown);
                        out = arithmetic(h.trim_start_matches("op_"), &a, &b);
                    }
                    "op_eq" | "op_seq" | "op_structural_equal" | "op_sne" | "op_lt" | "op_gt" | "op_lte" | "op_gte" | "op_not" => out = comparison(),
                    "op_fmt" | "op_itoa" | "op_ftoa" | "op_up" | "op_down" | "op_trim" | "op_join" => out = scalar("str"),
                    "op_atoi" => out = scalar("int"),
                    "op_atof" => out = scalar("float"),
                    "op_dcast" | "op_cast" => out = cast_type(ops.get(1).and_then(|v| v.imm)),
                    _ => out = unknown(),
                }
                for k in 0..pushes {
                    stack.push(if k == 0 { out.clone() } else { unknown() });
                }
            }
            Ins::Call(label_name) => {
                let arity = p.labels.get(&label_name).map(|&pc| p.param_count(pc)).unwrap_or(0);
                if stack.len() < arity { poisoned = true; stack.clear(); continue; }
                let at = stack.len() - arity;
                mark_used(&stack[at..], used_params);
                stack.truncate(at);
                stack.push(label_results.get(&label_name).cloned().unwrap_or_else(unknown));
            }
            Ins::Ret => {
                if !poisoned {
                    if let Some(top) = stack.last() {
                        mark_used(std::slice::from_ref(top), used_params);
                        result = Some(match result { Some(old) => merge(&old, top), None => top.clone() });
                    } else { result = Some(unknown()); }
                } else { result = Some(unknown()); }
                stack.clear();
                marks.clear();
                poisoned = false;
            }
            Ins::If | Ins::While | Ins::For => {
                if stack.len() >= 2 {
                    let at = stack.len() - 2;
                    mark_used(&stack[at..], used_params);
                    stack.truncate(at);
                } else { poisoned = true; stack.clear(); }
            }
            Ins::IfElse => {
                if stack.len() >= 3 {
                    let at = stack.len() - 3;
                    mark_used(&stack[at..], used_params);
                    stack.truncate(at);
                } else { poisoned = true; stack.clear(); }
            }
            Ins::Weave(tasks) => {
                let terminal = tasks.last().and_then(|t| task_label_name(p, t)).and_then(|name| label_results.get(&name).cloned()).unwrap_or_else(unknown);
                stack.push(terminal);
            }
            Ins::Send | Ins::CallExt(_) | Ins::Sys(_) | Ins::Extern(_) => {
                mark_used(&stack, used_params);
                poisoned = true;
                stack.clear();
            }
            Ins::Break | Ins::Cont | Ins::Goto(_) => {}
            Ins::IncLocal(name) | Ins::AddLocal(name) => {
                if let Some(param) = named_params.get(&name) { used_params.insert(*param); }
            }
            Ins::IncGlobal(_) | Ins::AddGlobal(_) => {}
        }
    }
    result.unwrap_or_else(unknown)
}

pub(crate) fn infer(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    actions: &[UrukAction],
    labels: &[UrukLabelEntry],
) -> Vec<UrukLabelContract> {
    let mut pcs: Vec<usize> = p.labels.values().copied().collect();
    pcs.sort_unstable();
    pcs.dedup();
    let mut task_n: HashMap<usize, usize> = HashMap::new();
    let mut graphs: Vec<Vec<WeaveMeta>> = Vec::new();
    for r in &p.ins {
        if let Ins::Weave(tasks) = &r.op {
            graphs.push(tasks.clone());
            for t in tasks { if let Some(pc) = task_entry_pc(p, t) { task_n.entry(pc).or_insert(t.inputs.len()); } }
        }
        if let Some(tasks) = &r.weave {
            graphs.push(tasks.clone());
            for t in tasks { if let Some(pc) = task_entry_pc(p, t) { task_n.entry(pc).or_insert(t.inputs.len()); } }
        }
    }

    // Saved Weave values are bound to shared/local names after their metadata
    // instruction. Keep only unambiguous names: a reassigned name cannot be
    // used to infer a particular graph's input contract.
    let mut graph_names: HashMap<String, usize> = HashMap::new();
    let mut ambiguous_names = HashSet::new();
    let mut graph_index = 0usize;
    for (i, r) in p.ins.iter().enumerate() {
        if matches!(&r.op, Ins::Weave(_)) { graph_index += 1; }
        if r.weave.is_some() {
            if let Some(name) = saved_weave_name(p, i) {
                if graph_names.contains_key(&name) {
                    ambiguous_names.insert(name);
                } else {
                    graph_names.insert(name, graph_index);
                }
            }
            graph_index += 1;
        }
    }
    for name in ambiguous_names { graph_names.remove(&name); }
    let mut job_tasks: HashMap<usize, Vec<(String, bool)>> = HashMap::new();
    for (i, r) in p.ins.iter().enumerate() {
        if !matches!(&r.op, Ins::Simple(h) if *h == "op_uruk_job") { continue; }
        let Some(name) = job_weave_name(p, i) else { continue; };
        let Some(&graph) = graph_names.get(&name) else { continue; };
        let Some(tasks) = graphs.get(graph) else { continue; };
        let entries = tasks.iter().filter_map(|task| {
            task_label_name(p, task).map(|label| (label, task.count > 1))
        }).collect();
        job_tasks.insert(i, entries);
    }
    let mut input_vals: HashMap<String, T> = HashMap::new();

    let workers = worker_sites(p);
    let mut param_vals: HashMap<String, Vec<T>> = HashMap::new();
    let mut required_vals: HashMap<String, Vec<T>> = HashMap::new();
    let mut used_vals: HashMap<String, HashSet<usize>> = HashMap::new();
    for action in actions {
        let types: Vec<T> = action.param_types.iter().map(|ty| ty.as_deref().map(scalar).unwrap_or_else(unknown)).collect();
        param_vals.insert(action.label.clone(), types.clone());
        required_vals.insert(action.label.clone(), types);
    }
    let mut results: HashMap<String, T> = HashMap::new();
    let mut worker_results: HashMap<String, T> = HashMap::new();
    let mut worker_required: HashMap<String, Vec<T>> = HashMap::new();
    let mut required_results: HashMap<String, T> = HashMap::new();

    for _ in 0..16 {
        // Producer results seed the receiving task's declared inputs, and
        // consumer requirements flow in the opposite direction.
        let mut next_required_results: HashMap<String, T> = HashMap::new();
        for graph in &graphs {
            for t in graph {
                let Some(consumer) = task_label_name(p, t) else { continue; };
                let values = param_vals.entry(consumer.clone()).or_default();
                values.resize(t.inputs.len(), unknown());
                let wanted = required_vals.get(&consumer).cloned().unwrap_or_default();
                for (k, &producer_index) in t.inputs.iter().enumerate() {
                    let Some(producer_meta) = graph.get(producer_index) else { continue; };
                    let Some(producer) = task_label_name(p, producer_meta) else { continue; };
                    if let Some(produced) = results.get(&producer) {
                        values[k] = merge_flow(&values[k], produced);
                    }
                    if let Some(requirement) = wanted.get(k) {
                        if requirement.ty != "unknown" {
                            // A fanout consumer receives elements, while its
                            // producer returns the collection containing them.
                            let edge_requirement = if t.count > 1 && requirement.ty != "list" {
                                scalar("list")
                            } else {
                                requirement.clone()
                            };
                            next_required_results.entry(producer.clone())
                                .and_modify(|old| *old = merge_requirement(old, &edge_requirement))
                                .or_insert(edge_requirement);
                        }
                    }
                }
            }
        }
        required_results = next_required_results;
        let mut next: HashMap<String, T> = HashMap::new();
        for (idx, &pc) in pcs.iter().enumerate() {
            let next_label = pcs.get(idx + 1).copied().unwrap_or(p.ins.len());
            let end = inference_end(p, pc, next_label);
            let Some(label) = name_at(p, pc) else { continue; };
            let mut used_params = HashSet::new();
            let value = infer_one(p, pc, end, task_n.get(&pc).copied(), &label, &mut param_vals, &results, &worker_results, &worker_required, &mut required_vals, models, &mut used_params, &job_tasks, &mut input_vals);
            used_vals.entry(label.clone()).or_default().extend(used_params);
            if std::env::var_os("NK_DEBUG_URUK_TYPES").is_some() {
                eprintln!("uruk type pc={} label={} task_n={:?} result={} params={:?}", pc, label, task_n.get(&pc), value.ty, param_vals.get(&label));
            }
            next.insert(label, value);
        }
        for (label, value) in next {
            results.entry(label.clone()).and_modify(|old| *old = merge_flow(old, &value)).or_insert(value);
        }
        for (operation, label) in &workers {
            if let Some(value) = results.get(label) {
                worker_results.entry(operation.clone()).and_modify(|old| *old = merge_flow(old, value)).or_insert_with(|| value.clone());
            }
            if let Some(requirement) = required_vals.get(label) {
                worker_required.entry(operation.clone()).and_modify(|old| merge_requirement_vec(old, requirement)).or_insert_with(|| requirement.clone());
            }
            let arity = p.labels.get(label).map(|&pc| p.param_count(pc)).unwrap_or(0);
            let unused_input = arity > 0
                && param_vals.get(label).and_then(|values| values.first())
                    .map(|value| value.ty == "unknown").unwrap_or(true)
                && !used_vals.get(label).map(|used| used.contains(&0)).unwrap_or(false);
            if unused_input {
                let values = worker_required.entry(operation.clone()).or_default();
                values.resize(1, unknown());
                values[0] = merge_requirement(&values[0], &scalar("any"));
            }
        }
    }

    let bounded: HashSet<String> = workers.iter().map(|(_, label)| label.clone()).collect();
    let mut out = Vec::new();
    for entry in labels {
        let result = results.get(&entry.label).cloned().unwrap_or_else(unknown);
        let required = required_results.get(&entry.label).cloned().unwrap_or_else(unknown);
        let actual_params = param_vals.get(&entry.label).cloned().unwrap_or_else(|| vec![unknown(); entry.arity]);
        let required_params = required_vals.get(&entry.label).cloned().unwrap_or_default();
        let params: Vec<T> = (0..entry.arity).map(|index| {
            let actual = actual_params.get(index).cloned().unwrap_or_else(unknown);
            match required_params.get(index) {
                Some(requirement) if requirement.ty != "unknown" => requirement.clone(),
                _ => actual,
            }
        }).collect();
        if result.ty == "unknown" && required.ty == "unknown" && params.iter().all(|p| p.ty == "unknown") { continue; }
        let used_params = used_vals.get(&entry.label);
        out.push(UrukLabelContract {
            label: entry.label.clone(),
            name: entry.name.clone(),
            arity: entry.arity,
            params: params.iter().enumerate().map(|(index, p)| {
                if p.ty != "unknown" { return Some(p.ty.clone()); }
                if required_params.get(index).map(|r| r.ty.as_str()) == Some("conflict") {
                    return Some("conflict".to_string());
                }
                if used_params.map(|used| used.contains(&index)).unwrap_or(false) {
                    None
                } else {
                    // An unused argument cannot affect the invocation. A used
                    // but unknown argument must remain missing and fail closed.
                    Some("any".to_string())
                }
            }).collect(),
            result: if result.ty == "unknown" { None } else { Some(result.ty.clone()) },
            required: if required.ty == "unknown" { None } else { Some(required.ty.clone()) },
            min: if result.ty == "int" { result.min } else { None },
            max: if result.ty == "int" { result.max } else { None },
            bounded: bounded.contains(&entry.label),
        });
    }
    out
}
