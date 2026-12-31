//! The Uruk build plan: what the compiler knows at build time about a
//! program that `use "uruk"` (Nmerkar-Uruk.md, "From one call to a durable
//! weave" / "Implementation and acceptance" — milestone 5's first half).
//!
//! The pass is **scoped to Uruk builds**: it runs on every program, but a
//! program that uses no `op_uruk_*` op (only `use "uruk"` lowers its ops to
//! those helpers) records no plan, changes nothing, and is untouched by
//! every check below. `on`/`job`/`input`/`every` are not reserved words
//! here — they are whatever their owner makes of them; uruk sites this pass
//! does not know are ignored, so the jobs ops can land without this file
//! changing.
//!
//! What it discovers, walking the merged program in pc order:
//!
//! * `model` sites — the literal name and `{ field type … }` schema, checked
//!   the way the host's `op_uruk_model` checks it at registration;
//! * `page`/`api`/`public` sites — the route pattern, the handler label (a
//!   bare label reference resolves to its fn cell), captures versus the
//!   handler's declared arity, and conflicting routes;
//! * `action` sites — the exposed label, its parameters, and name
//!   collisions between different labels;
//! * `show` sites — the published name of each component binding
//!   (`push-source-name` put it on the stack as a literal);
//! * `html` sites — the literal markup, parsed with the renderer's grammar
//!   (extensions/uruk/template.c): every interpolation expression resolved
//!   against the component's shown values, the runtime's own op table and
//!   the program's labels, and every declarative event binding resolved
//!   against the actions the component exposes — with the form's named
//!   controls matched to the action's browser arguments;
//! * `read`/`write` sites — the `"Model.field"` operand checked against the
//!   discovered models.
//!
//! What is a **diagnostic** (the build rejects it — no committed fixture
//! contradicts the check): structural registration errors — route
//! conflicts, captures over the handler's arity, a bad or duplicate model,
//! a duplicate action name, a value shown twice in one component, an
//! unknown model or field in `read`/`write`, handler-side ops in the
//! top-level flow, two labels sharing the bare name the label table is
//! keyed by, one event bound twice on the same element.
//!
//! Template-content violations are diagnostics too: an unexposed action, a
//! value that was not shown, a malformed event expression, a missing or
//! ambiguous form control, and an argument-count mismatch reject the build
//! at the template's source line. Runtime containment remains responsible
//! for failures in valid handlers and actions, not for an invalid template
//! that the build could have rejected.
//!
//! The plan lands on [`Program::uruk`], the IR dump prints it, and gen
//! emits the label table (`uf_uruk_ltab`) the native host's labels.c
//! consumes.

use crate::ast::*;
use crate::diag::Diagnostic;
use crate::front::Ctx;
use std::collections::{BTreeSet, HashMap};

/// The pass: pipeline position 6 (after `strict` — the plan describes the
/// final program). A no-op for every program without an uruk op.
pub fn run(p: &mut Program, _cx: &Ctx) -> Result<(), Diagnostic> {
    if !p.ops().any(|i| matches!(i, Ins::Simple(h) if h.starts_with("op_uruk_"))) {
        return Ok(());
    }
    let mut plan = UrukPlan::default();
    analyze(p, &mut plan)?;
    p.uruk = Some(plan);
    Ok(())
}

/// The component an instruction belongs to: the nearest preceding label
/// that is a user label (an internal continuation name starts with `__`).
///
/// This is not `Instr::body`: a Uruk route handler is registered with its
/// fn cell (a bare label reference — a `PushAddr`), never `Call`ed, so the
/// scope pass merges every handler into the top-level body 0 as a
/// "continuation". The component a template and its shows/actions belong
/// to is the handler *label*: `editor:`'s body starts at the label
/// `main:editor`, and a branch continuation inside it (`__q…`) is still
/// editor's. 0 is the top-level flow, where registrations live.
fn component_map(p: &Program) -> Vec<usize> {
    let mut pcs: Vec<usize> = p.labels.values().copied().collect();
    pcs.sort_unstable();
    pcs.dedup();
    let heads: Vec<usize> = pcs
        .into_iter()
        .filter(|&pc| {
            p.labels.iter().any(|(n, &l)| {
                l == pc && !n.rsplit(':').next().map_or(true, |b| b.starts_with("__"))
            })
        })
        .collect();
    let mut out = vec![0usize; p.ins.len()];
    let mut cur = 0usize;
    let mut hi = 0usize;
    for i in 0..p.ins.len() {
        while hi < heads.len() && heads[hi] <= i {
            cur = heads[hi];
            hi += 1;
        }
        out[i] = cur;
    }
    out
}

fn fail(line: u32, msg: String) -> Diagnostic {
    Diagnostic::user("uruk", Some(line), msg)
}

// ---------------- operand scanning ----------------

/// The instruction below `i`, skipping `op_uruk_public` (it pops the
/// handler and pushes it right back, so a registration's operands can sit
/// below one: `"/" home public page`).
fn back_pub(p: &Program, i: usize) -> Option<usize> {
    let mut k = i;
    while k > 0 {
        k -= 1;
        if matches!(&p.ins[k].op, Ins::Simple(h) if *h == "op_uruk_public") {
            continue;
        }
        return Some(k);
    }
    None
}

/// The instruction below `i`, skipping `op_uruk_public` and `Flush` (the
/// `ret html` rewrite leaves the flush between the markup literal and the
/// op: `PushS Flush html Ret`).
fn back_flush(p: &Program, i: usize) -> Option<usize> {
    let mut k = i;
    while k > 0 {
        k -= 1;
        match &p.ins[k].op {
            Ins::Flush => continue,
            Ins::Simple(h) if *h == "op_uruk_public" => continue,
            _ => return Some(k),
        }
    }
    None
}

fn str_at(p: &Program, i: Option<usize>) -> Option<String> {
    match i.map(|k| &p.ins[k].op) {
        Some(Ins::PushS(idx)) => Some(p.strings.get(*idx).cloned().unwrap_or_default()),
        _ => None,
    }
}

fn previous_value(p: &Program, mut i: usize) -> Option<usize> {
    while i > 0 {
        i -= 1;
        match p.ins[i].op {
            Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => continue,
            _ => return Some(i),
        }
    }
    None
}

fn value_name(p: &Program, i: usize) -> Option<String> {
    match &p.ins[i].op {
        Ins::LocalGetI(slot) | Ins::LocalSetI(slot) => p
            .local_names_of(p.ins[i].body)
            .and_then(|names| names.get(*slot))
            .cloned(),
        Ins::LocalGet(name) | Ins::LocalSet(name) => Some(name.clone()),
        _ => None,
    }
}

fn field_type<'a>(models: &'a HashMap<String, Vec<(String, String)>>, op: &str) -> Option<&'a str> {
    let (model, field) = op.split_once('.')?;
    let ty = models.get(model)?.iter().find(|(name, _)| name == field)?.1.as_str();
    if let Some(target) = ty.strip_prefix("ref:") {
        return is_model_ident(target).then_some("int");
    }
    Some(ty)
}

/// Collect field operands from a literal descriptor list immediately before
/// a bulk write. The list may contain nested dictionary literals; a `field`
/// key followed by a literal `Model.field` value is the descriptor's field.
/// Computed descriptors are deliberately not guessed: they receive no
/// compile-time write grant and remain subject to the runtime check.
fn literal_batch_fields(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    at: usize,
) -> Vec<String> {
    let mut end = at;
    let start = loop {
        if end == 0 { return Vec::new(); }
        end -= 1;
        match &p.ins[end].op {
            Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => continue,
            Ins::ListLit => break p.ins[end].lit_start,
            _ => return Vec::new(),
        }
    };
    let Some(start) = start else { return Vec::new(); };
    let mut fields = Vec::new();
    for k in start + 1..end {
        let si = match &p.ins[k].op { Ins::PushS(si) => *si, _ => continue };
        if p.strings.get(si).map(String::as_str) != Some("field") { continue; }
        let mut j = k + 1;
        while j < end && matches!(&p.ins[j].op, Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop) { j += 1; }
        if j >= end { continue; }
        let value = match &p.ins[j].op { Ins::PushS(value) => *value, _ => continue };
        if let Some(op) = p.strings.get(value) {
            if field_type(models, op).is_some() && !fields.contains(op) { fields.push(op.clone()); }
        }
    }
    fields
}

fn validate_field_operand(
    models: &HashMap<String, Vec<(String, String)>>,
    dynamic_model: bool,
    known_models: bool,
    line: u32,
    op: &str,
) -> Result<(), Diagnostic> {
    let Some((model, field)) = op.split_once('.') else { return Ok(()); };
    match models.get(model) {
        Some(fields) => {
            if !fields.iter().any(|(name, _)| name == field) {
                return Err(fail(line, format!("uruk: model {} has no field '{}'", model, field)));
            }
        }
        None if known_models && !dynamic_model => {
            return Err(fail(line, format!("uruk: unknown model '{}'", model)));
        }
        None => {}
    }
    Ok(())
}

/// Locate the model-field operand of a write on its source line. Boolean and
/// explicitly cast values add instructions between the field and `write`, so
/// a fixed two-instruction lookback misses them. The field is the earliest
/// matching model-field string on that line; a string used as the value cannot
/// be mistaken for it. Fall back to the original lookback for synthesized or
/// multi-line expressions.
fn write_field_at(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    at: usize,
) -> Option<usize> {
    let line = p.ins[at].line;
    let file = p.ins[at].file;
    if line == 0 {
        return None;
    }
    let mut candidates = Vec::new();
    for k in (0..at).rev() {
        let instruction = &p.ins[k];
        if instruction.line != line || instruction.file != file {
            break;
        }
        if matches!(instruction.op, Ins::Simple(h) if h == "op_uruk_write") {
            break;
        }
        if matches!(instruction.op, Ins::PushS(_)) {
            if let Some(op) = str_at(p, Some(k)) {
                if field_type(models, &op).is_some() {
                    candidates.push(k);
                }
            }
        }
    }
    candidates.pop()
}

fn instantaneous_type(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    at: usize,
    values: &HashMap<(usize, usize), String>,
    names: &HashMap<(usize, String), String>,
) -> Option<String> {
    match &p.ins[at].op {
        Ins::PushS(_) => Some("str".to_string()),
        Ins::PushI(_) => Some("int".to_string()),
        Ins::PushF(_) => Some("float".to_string()),
        Ins::Simple(h) if *h == "op_uruk_read" => {
            let field_at = previous_value(p, at)?;
            let op = str_at(p, Some(field_at))?;
            field_type(models, &op).map(str::to_string)
        }
        Ins::Simple(h) if *h == "op_len" => Some("int".to_string()),
        Ins::Simple(h) if *h == "op_structural_equal" => Some("bool".to_string()),
        Ins::LocalGetI(slot) | Ins::LocalSetI(slot) => values.get(&(p.ins[at].body, *slot)).cloned(),
        Ins::LocalGet(name) | Ins::LocalSet(name) => names.get(&(p.ins[at].body, name.clone())).cloned(),
        _ => None,
    }
}

fn derive_action_types(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    actions: &mut [UrukAction],
    writes: &[UrukFieldSite],
) {
    let labels: Vec<usize> = p.labels.values().copied().collect();
    for action in actions {
        let end = labels.iter().find(|&&next| next > action.pc).copied().unwrap_or(p.ins.len());
        for site in writes {
            if site.pc < action.pc || site.pc >= end {
                continue;
            }
            let Some(ty) = field_type(models, &site.op) else { continue };
            let Some(value_at) = previous_value(p, site.pc) else { continue };
            let Some(name) = value_name(p, value_at) else { continue };
            if let Some(index) = action.params.iter().position(|param| *param == name) {
                action.param_types[index] = Some(ty.to_string());
                action.param_fields[index] = Some(site.op.clone());
            }
        }
    }
}

fn derive_show_types(
    p: &Program,
    models: &HashMap<String, Vec<(String, String)>>,
    shows: &mut [UrukShow],
) {
    let mut values: HashMap<(usize, usize), String> = HashMap::new();
    let mut names: HashMap<(usize, String), String> = HashMap::new();
    for i in 0..p.ins.len() {
        if p.ins[i].param_guard.is_some() {
            continue;
        }
        let Some(producer) = previous_value(p, i) else { continue };
        let Some(ty) = instantaneous_type(p, models, producer, &values, &names) else { continue };
        match &p.ins[i].op {
            Ins::LocalSetI(slot) => {
                values.insert((p.ins[i].body, *slot), ty);
            }
            Ins::LocalSet(name) => {
                names.insert((p.ins[i].body, name.clone()), ty);
            }
            _ => {}
        }
    }
    for show in shows {
        let mut at = show.pc;
        if at > 0 && matches!(p.ins[at - 1].op, Ins::PushS(_)) {
            at -= 1;
        }
        let Some(value_at) = previous_value(p, at) else { continue };
        show.value_type = instantaneous_type(p, models, value_at, &values, &names);
    }
}

fn ident_char(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_'
}

fn is_ident(s: &str) -> bool {
    !s.is_empty() && s.bytes().all(ident_char)
}

/// Model and field names cross the `Model#id;` scope-token and
/// `Model.field` read/write grammar. Keep them to a bounded identifier so
/// those encodings cannot be confused or truncated.
fn is_model_ident(s: &str) -> bool {
    let b = s.as_bytes();
    !b.is_empty()
        && b.len() <= 63
        && (b[0].is_ascii_alphabetic() || b[0] == b'_')
        && b.iter().all(|&c| ident_char(c))
}

/// The model field types the host accepts (store.c: "dict { field type … }
/// of scalars (int, str, float, bool)").
const FIELD_TYPES: [&str; 4] = ["int", "str", "float", "bool"];

/// The template expression ops (template.c `uruk_ops`): name → arity. Each
/// keeps its Nmerkar meaning; a template call of one is checked against
/// the arity the renderer enforces per request.
const TEMPLATE_OPS: [(&str, usize); 12] = [
    ("format_int", 1),
    ("format_float", 1),
    ("to_json", 1),
    ("uppercase", 1),
    ("lowercase", 1),
    ("trim", 1),
    ("length", 1),
    ("not", 1),
    ("eq", 2),
    ("lt", 2),
    ("gt", 2),
    ("add", 2),
];

/// Elements whose content is text (no element inside them is one), so an
/// interpolation there is escaped text (template.c `uruk_is_textel`).
fn is_textel(tag: &str) -> bool {
    tag == "textarea" || tag == "title" || tag == "option"
}

/// Elements whose content is not markup: braces belong to the script or the
/// stylesheet (template.c `uruk_is_raw`).
fn is_raw(tag: &str) -> bool {
    tag == "script" || tag == "style"
}

// ---------------- the analysis ----------------

struct Site {
    pc: usize,
    comp: usize,
    line: u32,
    file: usize,
    op: &'static str, // the uruk word: "model", "page", …
}

fn label_name_at(p: &Program, task: &WeaveMeta) -> Option<String> {
    p.labels.iter().find(|(name, _)| {
        let bare = name.rsplit(':').next().unwrap_or(name);
        bare == task.name && !bare.starts_with("__")
    }).map(|(name, _)| name.clone())
}

/// Map each saved Weave variable to the mangled labels of its tasks.  The
/// graph metadata is attached to a load immediately before the variable's
/// store, so a short forward scan recovers the source-level name without
/// guessing through arbitrary computations.
fn saved_weave_names(p: &Program) -> HashMap<String, Vec<String>> {
    let mut out = HashMap::new();
    for (i, r) in p.ins.iter().enumerate() {
        let Some(tasks) = &r.weave else { continue; };
        let mut variable = None;
        for j in i + 1..p.ins.len().min(i + 12) {
            match &p.ins[j].op {
                Ins::SetV(name) | Ins::LocalSet(name) => {
                    variable = Some(name.clone());
                    break;
                }
                Ins::LocalSetI(slot) => {
                    if let Some(name) = p.local_names_of(p.ins[j].body)
                        .and_then(|names| names.get(*slot)).cloned()
                    {
                        variable = Some(name);
                        break;
                    }
                }
                _ => {}
            }
            if p.ins[j].weave.is_some() { break; }
        }
        let Some(variable) = variable else { continue; };
        let labels = tasks.iter().filter_map(|task| label_name_at(p, task)).collect();
        out.insert(variable, labels);
    }
    out
}

/// Record the callable labels and saved-Weave task labels granted to one
/// action.  Unknown/dynamic targets deliberately produce no grant; the host
/// must reject their staged jobs rather than guessing at authority.
fn derive_action_jobs(
    p: &Program,
    sites: &[Site],
    action: &mut UrukAction,
    saved: &HashMap<String, Vec<String>>,
) {
    let mut grants = Vec::new();
    for site in sites.iter().filter(|site| {
        site.comp == action.pc && matches!(site.op, "job" | "every")
    }) {
        let mut j = site.pc;
        for _ in 0..8 {
            if j == 0 { break; }
            j -= 1;
            match &p.ins[j].op {
                Ins::PushAddr(label) => {
                    grants.push(label.clone());
                    break;
                }
                Ins::GetV(name) => {
                    if let Some(labels) = saved.get(name) { grants.extend(labels.iter().cloned()); }
                    break;
                }
                Ins::LocalGetI(slot) => {
                    let name = p.local_names_of(p.ins[j].body)
                        .and_then(|names| names.get(*slot)).cloned();
                    if let Some(labels) = name.as_ref().and_then(|name| saved.get(name)) {
                        grants.extend(labels.iter().cloned());
                    }
                    break;
                }
                Ins::PushS(_) | Ins::Flush | Ins::Strict | Ins::Loose | Ins::Nop => {}
                Ins::Simple(h) if *h == "op_uruk_on" || *h == "op_uruk_public" => {}
                _ => break,
            }
        }
    }
    grants.sort();
    grants.dedup();
    action.jobs = grants;
}

/// Derive the supervised write allowlist for an action. Parameter fields and
/// write grants are different contracts: a zero-argument action can write a
/// row, and one action can write more fields than it has parameters. Follow
/// static calls as well, since the isolated invocation stages writes made by
/// a helper in the same transaction as the action's own writes.
fn derive_action_writes(
    p: &Program,
    component: &[usize],
    actions: &mut [UrukAction],
    writes: &[UrukFieldSite],
) {
    let mut calls: HashMap<usize, Vec<usize>> = HashMap::new();
    for (i, instruction) in p.ins.iter().enumerate() {
        let Ins::Call(label) = &instruction.op else { continue };
        let Some(&target) = p.labels.get(label) else { continue };
        calls.entry(component[i]).or_default().push(target);
    }
    for action in actions {
        let mut fields = BTreeSet::new();
        let mut pending = vec![action.pc];
        let mut seen = BTreeSet::new();
        while let Some(pc) = pending.pop() {
            if !seen.insert(pc) {
                continue;
            }
            fields.extend(writes.iter().filter(|site| site.comp == pc).map(|site| site.op.clone()));
            if let Some(targets) = calls.get(&pc) {
                pending.extend(targets.iter().copied());
            }
        }
        action.write_fields = fields.into_iter().collect();
    }
}

fn task_input_counts(p: &Program) -> HashMap<usize, usize> {
    let mut out = HashMap::new();
    let entry_pc = |task: &WeaveMeta| {
        p.labels.iter().find(|(name, _)| {
            let bare = name.rsplit(':').next().unwrap_or(name);
            bare == task.name && !bare.starts_with("__")
        }).map(|(_, &pc)| pc).unwrap_or(task.pc)
    };
    for r in &p.ins {
        if let Ins::Weave(tasks) = &r.op {
            for task in tasks { out.entry(entry_pc(task)).or_insert(task.inputs.len()); }
        }
        if let Some(tasks) = &r.weave {
            for task in tasks { out.entry(entry_pc(task)).or_insert(task.inputs.len()); }
        }
    }
    out
}

fn analyze(p: &Program, plan: &mut UrukPlan) -> Result<(), Diagnostic> {
    let task_input_counts = task_input_counts(p);
    // the component (nearest preceding user label, 0 = the top-level flow)
    // every site belongs to
    let component = component_map(p);
    // every uruk site, in pc order (execution order)
    let mut sites: Vec<Site> = Vec::new();
    for (i, r) in p.ins.iter().enumerate() {
        if let Ins::Simple(h) = &r.op {
            if let Some(w) = h.strip_prefix("op_uruk_") {
                sites.push(Site { pc: i, comp: component[i], line: r.line, file: r.file, op: w });
            }
        }
    }

    // handler-side ops may not run in the top-level flow: there is no
    // request there (the host's own message)
    for s in &sites {
        if s.comp == 0 && matches!(s.op, "show" | "action" | "read" | "write" | "html" | "urfield" | "urfields" | "urwrites" | "urlink" | "urdefer") {
            return Err(fail(s.line, format!("uruk: {}: only inside a handler", s.op)));
        }
    }

    // serve sites (per component): a registration after the host started serving
    // is the host's own error — catch the same-flow case statically
    let mut serve: HashMap<usize, usize> = HashMap::new(); // comp → earliest serve pc
    for s in &sites {
        if s.op == "serve" {
            serve.entry(s.comp).and_modify(|pc| *pc = (*pc).min(s.pc)).or_insert(s.pc);
        }
    }

    // ---- models: the literal name and schema ----
    let mut models: HashMap<String, Vec<(String, String)>> = HashMap::new();
    let mut dynamic_model = false; // a schema the build could not read
    for s in &sites {
        if s.op != "model" {
            continue;
        }
        // "Note" { "owner" "int" … } model — PushS(name) DictStart PushS… DictLit
        let Some(dl) = back_pub(p, s.pc) else { continue };
        let lit_start = match &p.ins[dl].op {
            Ins::DictLit => p.ins[dl].lit_start,
            _ => None,
        };
        let Some(ds) = lit_start else {
            dynamic_model = true;
            continue; // a computed schema: the host validates it at registration
        };
        let name = str_at(p, ds.checked_sub(1));
        let Some(name) = name else {
            dynamic_model = true;
            continue;
        };
        // the fields: PushS pairs between the DictStart and the DictLit
        let mut words: Vec<String> = Vec::new();
        let mut literal = true;
        for k in (ds + 1)..dl {
            match &p.ins[k].op {
                Ins::PushS(idx) => words.push(p.strings.get(*idx).cloned().unwrap_or_default()),
                _ => literal = false,
            }
        }
        if !literal || words.len() % 2 != 0 {
            dynamic_model = true;
            continue;
        }
        if name.is_empty() {
            return Err(fail(s.line, "uruk: model: a model needs a name".to_string()));
        }
        if !is_model_ident(&name) {
            return Err(fail(
                s.line,
                format!("uruk: model: '{}' is not a valid model name (an identifier of at most 63 characters)", name),
            ));
        }
        let fields: Vec<(String, String)> = words.chunks(2).map(|c| (c[0].clone(), c[1].clone())).collect();
        for (f, t) in &fields {
            if f.is_empty() {
                return Err(fail(s.line, format!("uruk: model {}: a field needs a name", name)));
            }
            if !is_model_ident(f) {
                return Err(fail(
                    s.line,
                    format!("uruk: model {}: field '{}' must be an identifier of at most 63 characters", name, f),
                ));
            }
            if f == "id" || f == "revision" {
                return Err(fail(
                    s.line,
                    format!(
                        "uruk: model {}: '{}' is implicit (the key and the revision) and cannot be declared",
                        name, f
                    ),
                ));
            }
            if fields.iter().filter(|(g, _)| g == f).count() > 1 {
                return Err(fail(s.line, format!("uruk: model {}: field '{}' is declared twice", name, f)));
            }
            let is_ref = t.strip_prefix("ref:").map(is_model_ident).unwrap_or(false);
            if !FIELD_TYPES.contains(&t.as_str()) && !is_ref {
                let types = if t.starts_with("ref:") { "(int, str, float, bool, ref:Model)" } else { "(int, str, float, bool)" };
                return Err(fail(
                    s.line,
                    format!(
                        "uruk: model {}: field '{}' has unknown type '{}' {}",
                        name, f, t, types
                    ),
                ));
            }
            if f == "owner" && t != "int" {
                return Err(fail(s.line, format!("uruk: model {}: an 'owner' field is an int (the principal's id)", name)));
            }
        }
        if let Some(&sp) = serve.get(&s.comp) {
            if sp < s.pc {
                return Err(fail(s.line, "uruk: model: register models before `ret serve`".to_string()));
            }
        }
        if models.contains_key(&name) {
            return Err(fail(s.line, format!("uruk: model: '{}' is registered twice", name)));
        }
        models.insert(name.clone(), fields.clone());
        plan.models.push(UrukModel { name, fields, line: s.line, file: s.file });
    }

    // ---- routes: the pattern, the handler, conflicts, captures ----
    // `public` passes its handler through and marks the next registration
    // in the same flow (the host's `uruk_next_public`, scoped statically to
    // the flow it was written in)
    let mut pending_public: HashMap<usize, bool> = HashMap::new(); // comp → the next registration is public
    let mut handler_captures: HashMap<String, Option<usize>> = HashMap::new(); // label → captures (None: ambiguous)
    for s in &sites {
        if s.op == "public" {
            pending_public.insert(s.comp, true);
            continue;
        }
        if s.op != "page" && s.op != "api" {
            continue;
        }
        if let Some(&sp) = serve.get(&s.comp) {
            if sp < s.pc {
                return Err(fail(
                    s.line,
                    format!("uruk: {}: register routes before `ret serve`", s.op),
                ));
            }
        }
        let handler_at = back_pub(p, s.pc);
        let handler = match handler_at.map(|k| &p.ins[k].op) {
            Some(Ins::PushAddr(l)) => Some(l.clone()),
            _ => None, // a fn-valued operand: the runtime takes it, the plan cannot name it
        };
        let pattern = str_at(p, handler_at.and_then(|k| back_pub(p, k)));
        let Some(pattern) = pattern else { continue }; // a computed route: the host validates it
        // the host's pattern rule (page.c uruk_route_new / uruk_seg_ok)
        if !pattern.starts_with('/') {
            return Err(fail(s.line, format!("uruk: route '{}' must start with /", pattern)));
        }
        if pattern.starts_with("/_uruk") {
            return Err(fail(s.line, format!("uruk: route '{}': /_uruk/ is the host's own prefix", pattern)));
        }
        let segments: Vec<String> = pattern.split('/').filter(|seg| !seg.is_empty()).map(String::from).collect();
        if segments.len() > 16 {
            return Err(fail(s.line, format!("uruk: route '{}': too many segments", pattern)));
        }
        for seg in &segments {
            let body = seg.strip_prefix(':').unwrap_or(seg);
            if body.is_empty() || !body.bytes().all(|c| ident_char(c) || c == b'-') {
                return Err(fail(
                    s.line,
                    format!(
                        "uruk: route '{}': bad segment '{}' (letters, digits, _ and -; or :name to capture)",
                        pattern, seg
                    ),
                ));
            }
        }
        let captures = segments.iter().filter(|seg| seg.starts_with(':')).count();
        if let Some(h) = &handler {
            if let Some(&pc) = p.labels.get(h.as_str()) {
                let arity = p.param_count(pc);
                if captures > arity {
                    return Err(fail(
                        s.line,
                        format!(
                            "uruk: route '{}' captures {} segment(s) but handler {} declares {} parameter(s)",
                            pattern, captures, h, arity
                        ),
                    ));
                }
            }
            // a handler with routes of differing capture counts: the
            // browser-argument checks below cannot know which page ran
            let e = handler_captures.entry(h.clone()).or_insert(Some(captures));
            if e.map_or(true, |c| c != captures) {
                *e = None;
            }
        }
        // conflicts: the host compares segment shapes (page.c uruk_route_register)
        for r in &plan.routes {
            let same = r.segments.len() == segments.len()
                && r.segments
                    .iter()
                    .zip(&segments)
                    .all(|(a, b)| a == b || (a.starts_with(':') && b.starts_with(':')));
            if same {
                return Err(fail(
                    s.line,
                    format!(
                        "uruk: route '{}' conflicts with '{}' ({} and {} both handle it)",
                        pattern,
                        r.pattern,
                        r.handler.as_deref().unwrap_or("?"),
                        handler.as_deref().unwrap_or("?")
                    ),
                ));
            }
        }
        let public = pending_public.remove(&s.comp).unwrap_or(false);
        plan.routes.push(UrukRoute {
            pattern,
            segments,
            handler,
            public,
            api: s.op == "api",
            line: s.line,
            file: s.file,
        });
    }

    // ---- actions: one exposure per (component, label) ----
    // (the exposure site's pc, the action it exposes)
    let mut actions_by_comp: HashMap<usize, Vec<(usize, UrukAction)>> = HashMap::new(); // comp → exposures
    let mut action_names: HashMap<String, String> = HashMap::new(); // bare name → label
    for s in &sites {
        if s.op != "action" {
            continue;
        }
        let Some(Ins::PushAddr(label)) = back_pub(p, s.pc).map(|k| &p.ins[k].op) else { continue };
        let Some(&pc) = p.labels.get(label.as_str()) else { continue };
        let name = label.rsplit(':').next().unwrap_or(label).to_string();
        if let Some(other) = action_names.get(&name) {
            if other != label {
                return Err(fail(s.line, format!("uruk: action '{}' is exposed twice by different labels", name)));
            }
        }
        action_names.insert(name.clone(), label.clone());
        let params: Vec<String> = p
            .params_of(pc)
            .map(|ps| {
                ps.iter()
                    .map(|x| match x {
                        Param::Local(n) | Param::Global(n) => n.clone(),
                        Param::Discard => "_".to_string(),
                    })
                    .collect()
            })
            .unwrap_or_default();
        let param_types = vec![None; params.len()];
        let param_fields = vec![None; params.len()];
        let write_fields = Vec::new();
        let a = UrukAction {
            name,
            label: label.clone(),
            pc,
            arity: params.len(),
            params,
            param_types,
            param_fields,
            write_fields,
            jobs: Vec::new(),
            comp: s.comp,
            line: s.line,
            file: s.file,
        };
        // the same label exposed twice in one component changes nothing (host: no-op)
        let v = actions_by_comp.entry(s.comp).or_default();
        if !v.iter().any(|(_, x)| x.label == a.label) {
            v.push((s.pc, a));
        }
    }

    let saved_weaves = saved_weave_names(p);
    for actions in actions_by_comp.values_mut() {
        for (_, action) in actions {
            derive_action_jobs(p, &sites, action, &saved_weaves);
        }
    }

    // ---- shows: one public name per component (the proposal: "The
    // compiler rejects … a duplicate public name") ----
    let mut shows_by_comp: HashMap<usize, Vec<(String, usize)>> = HashMap::new(); // comp → (name, site pc)
    for s in &sites {
        if s.op != "show" {
            continue;
        }
        let Some(name) = str_at(p, back_pub(p, s.pc)) else { continue };
        if name.is_empty() {
            return Err(fail(s.line, "uruk: show: the binding needs a name".to_string()));
        }
        let v = shows_by_comp.entry(s.comp).or_default();
        if v.iter().any(|(n, _)| *n == name) {
            return Err(fail(
                s.line,
                format!(
                    "uruk: show: '{}' is published twice in this component — a public name is one binding; rename one",
                    name
                ),
            ));
        }
        v.push((name.clone(), s.pc));
        plan.shows.push(UrukShow { name, pc: s.pc, value_type: None, comp: s.comp, line: s.line, file: s.file });
    }

    // ---- reads and writes: the "Model.field" operand against the models ----
    for s in &sites {
        if s.op == "urinvoke" { continue; }
        if s.op == "urwrites" {
            for op in literal_batch_fields(p, &models, s.pc) {
                validate_field_operand(&models, dynamic_model, !plan.models.is_empty(), s.line, &op)?;
                plan.writes.push(UrukFieldSite { op, pc: s.pc, comp: s.comp, line: s.line, file: s.file });
            }
            continue;
        }
        let is_read = s.op == "read" || s.op == "urfield";
        let is_write = s.op == "write" || s.op == "urlink";
        if !is_read && !is_write {
            continue;
        }
        // read: [input][opname]; write: [id][field][value] — the string is
        // one and two below the op respectively
        let Some(k) = back_pub(p, s.pc) else { continue };
        let field_at = if is_write {
            write_field_at(p, &models, s.pc).or_else(|| back_pub(p, k))
        } else {
            Some(k)
        };
        let Some(field_at) = field_at else { continue };
        let Some(op) = str_at(p, Some(field_at)) else { continue };
        validate_field_operand(&models, dynamic_model, !plan.models.is_empty(), s.line, &op)?;
        let site = UrukFieldSite { op, pc: s.pc, comp: s.comp, line: s.line, file: s.file };
        if is_read {
            plan.reads.push(site);
        } else {
            plan.writes.push(site);
        }
    }

    // Derive types only after every registration and field site is known.
    let mut typed_actions: Vec<UrukAction> = actions_by_comp
        .values()
        .flat_map(|items| items.iter().map(|(_, action)| action.clone()).collect::<Vec<_>>())
        .collect();
    derive_action_types(p, &models, &mut typed_actions, &plan.writes);
    for items in actions_by_comp.values_mut() {
        for (_, action) in items {
            if let Some(typed) = typed_actions.iter().find(|candidate| candidate.pc == action.pc) {
                action.param_types = typed.param_types.clone();
                action.param_fields = typed.param_fields.clone();
            }
        }
    }
    derive_show_types(p, &models, &mut plan.shows);

    // ---- the label table: every non-internal label, keyed by the bare
    // name a template writes (labels.c `uruk_label_lookup`). A name two
    // labels share would resolve to the first silently: reject it. ----
    let mut ordered: Vec<(&String, &usize)> = p.labels.iter().collect();
    ordered.sort_by_key(|(n, pc)| (**pc, n.as_str()));
    let mut by_name: HashMap<String, String> = HashMap::new();
    for (label, &pc) in &ordered {
        let bare = label.rsplit(':').next().unwrap_or(label);
        if bare.starts_with("__") {
            continue; // internal (anon bodies, weave skips): never template-reachable
        }
        if let Some(other) = by_name.get(bare) {
            if other.as_str() != label.as_str() {
                let same_entry = match (p.labels.get(other), p.labels.get(label.as_str())) {
                    (Some(a), Some(b)) => a == b,
                    _ => false,
                };
                if !same_entry {
                    return Err(fail(
                        p.line_of(pc),
                        format!(
                            "uruk: two labels share the template name '{}' — {} and {}: rename one (the label table is keyed by the name a template writes)",
                            bare, other, label
                        ),
                    ));
                }
                /* A PUB alias and its qualified label are the same entry;
                   keep one table row rather than rejecting a valid MTU. */
                continue;
            }
        }
        by_name.insert(bare.to_string(), (*label).clone());
        plan.labels.push(UrukLabelEntry {
            name: bare.to_string(),
            label: (*label).clone(),
            pc,
            arity: task_input_counts.get(&pc).copied().unwrap_or_else(|| p.param_count(pc)),
        });
    }

    // Materialize the action list before inference: template checks and the
    // host contract both need the same action metadata.
    plan.actions = actions_by_comp
        .values()
        .flat_map(|v| v.iter().map(|(_, a)| a.clone()))
        .collect::<Vec<_>>();
    plan.actions.sort_by_key(|a| a.pc);
    derive_action_writes(p, &component, &mut plan.actions, &plan.writes);

    // Infer label boundary contracts before checking templates: a template
    // call can then be checked against the same parameter/result schemas the
    // native job/worker boundaries use.
    plan.contracts = super::uruk_types::infer(p, &models, &plan.actions, &plan.labels);
    let contracts = plan.contracts.clone();
    for action in &mut plan.actions {
        if let Some(contract) = contracts.iter().find(|c| c.label == action.label) {
            for (index, ty) in contract.params.iter().enumerate() {
                if index >= action.param_types.len() {
                    action.param_types.resize(index + 1, None);
                }
                if action.param_types[index].is_none() {
                    if let Some(ty) = ty {
                        if ty.as_str() != "any" {
                            action.param_types[index] = Some(ty.clone());
                        }
                    }
                }
            }
        }
    }

    // ---- templates: parse the literal markup, check it against the
    // component's shown values and exposed actions ----
    let label_pcs: HashMap<String, usize> = plan.labels.iter().map(|l| (l.name.clone(), l.pc)).collect();
    let contracts_by_name: HashMap<String, UrukLabelContract> = plan
        .contracts
        .iter()
        .map(|c| (c.name.clone(), c.clone()))
        .collect();
    for s in &sites {
        if s.op != "html" {
            continue;
        }
        // PushS Flush html — the flush sits between the markup and the op
        let Some(at) = back_flush(p, s.pc) else { continue };
        let Some(markup) = str_at(p, Some(at)) else { continue };
        let sidx = match &p.ins[at].op {
            Ins::PushS(idx) => *idx,
            _ => continue,
        };
        let mut template = UrukTemplate {
            string: sidx,
            comp: s.comp,
            events: Vec::new(),
            findings: Vec::new(),
            line: s.line,
            file: s.file,
        };
        // the component: what the handler has shown and exposed before this
        // site renders (pc order is execution order)
        let shown: Vec<String> = shows_by_comp
            .get(&s.comp)
            .map(|v| v.iter().filter(|(_, pc)| *pc < s.pc).map(|(n, _)| n.clone()).collect())
            .unwrap_or_default();
        let actions: Vec<UrukAction> = actions_by_comp
            .get(&s.comp)
            .map(|v| v.iter().filter(|(spc, _)| *spc < s.pc).map(|(_, a)| a.clone()).collect())
            .unwrap_or_default();
        // the component's page: its route's captures, when the component is
        // an unambiguous route handler
        let comp_label = ordered.iter().find(|(_, pc)| **pc == s.comp).map(|(n, _)| (*n).clone());
        let route_captures = comp_label.as_ref().and_then(|l| handler_captures.get(l).copied().flatten());
        let shown_types = plan
            .shows
            .iter()
            .filter(|show| show.comp == s.comp && show.pc < s.pc)
            .map(|show| (show.name.clone(), show.value_type.clone()))
            .collect();
        let cx = TplCx { p, shown, shown_types, actions, route_captures, label_pcs: &label_pcs, contracts: &contracts_by_name };
        let doc = parse_template(&markup, &mut template.findings);
        let mut dups = Vec::new();
        cx.check_doc(&doc, &mut template.events, &mut template.findings, &mut dups);
        if let Some(dup) = dups.first() {
            return Err(fail(s.line, format!("uruk: {}", dup)));
        }
        if let Some(finding) = template.findings.first() {
            return Err(fail(s.line, format!("uruk: {}", finding)));
        }
        plan.templates.push(template);
    }

    Ok(())
}

// ---------------- the template grammar ----------------
// A faithful-enough mirror of extensions/uruk/template.c: text runs,
// comments, doctypes, close tags, open tags with bare/quoted/unquoted
// attributes, text elements and raw-text elements. Where the renderer
// walks forward without a tree, this pass pairs close tags so a form's
// control subtree is knowable.

#[derive(Clone, Debug)]
struct TplAttr {
    name: String,
    value: Option<String>,
}

#[derive(Clone, Debug)]
struct TplEl {
    tag: String,
    attrs: Vec<TplAttr>,
    /// textel/raw content, verbatim (a text element's is interpolated; a
    /// raw one's is never scanned)
    content: Option<String>,
    kids: Vec<usize>,
    enclosing_form: Option<usize>,
}

/// The parsed document: `els[0]` is the virtual root, texts hang off their
/// enclosing element.
#[derive(Debug)]
struct TplDoc {
    els: Vec<TplEl>,
    texts: Vec<(usize, String)>,
}

fn parse_template(markup: &str, findings: &mut Vec<String>) -> TplDoc {
    let b = markup.as_bytes();
    let n = b.len();
    let mut doc = TplDoc {
        els: vec![TplEl {
            tag: String::new(),
            attrs: Vec::new(),
            content: None,
            kids: Vec::new(),
            enclosing_form: None,
        }],
        texts: Vec::new(),
    };
    let mut open: Vec<usize> = vec![0];
    let mut i = 0usize;
    while i < n {
        if b[i] != b'<' {
            let mut j = i;
            while j < n && b[j] != b'<' {
                j += 1;
            }
            doc.texts.push((*open.last().unwrap(), markup[i..j].to_string()));
            i = j;
            continue;
        }
        let rest = &markup[i..];
        if rest.starts_with("<!--") {
            i = rest.find("-->").map(|k| i + k + 3).unwrap_or(n);
            continue;
        }
        let next = b.get(i + 1).copied().unwrap_or(0);
        if next == b'!' || next == b'?' {
            i = markup[i..].find('>').map(|k| i + k + 1).unwrap_or(n);
            continue;
        }
        if next == b'/' {
            // a close tag: pair it with the nearest matching open element
            let end = markup[i..].find('>').map(|k| i + k + 1).unwrap_or(n);
            let name = markup[(i + 2).min(end.saturating_sub(1))..end.saturating_sub(1)]
                .trim()
                .to_ascii_lowercase();
            if !name.is_empty() {
                if let Some(pos) = open.iter().rposition(|&id| id != 0 && doc.els[id].tag == name) {
                    open.truncate(pos);
                }
            }
            i = end;
            continue;
        }
        if next.is_ascii_alphabetic() {
            i = open_tag(&mut doc, &mut open, markup, i, findings);
            continue;
        }
        i += 1; // the renderer emits &lt; for a stray '<'
    }
    doc
}

/// `</tag` at or after `from` (a close tag, not a longer name) — template.c
/// `uruk_find_close`.
fn find_close(markup: &str, from: usize, tag: &str) -> Option<usize> {
    let want = format!("</{}", tag);
    let b = markup.as_bytes();
    let mut k = from;
    while k + want.len() <= b.len() {
        if markup[k..k + want.len()].eq_ignore_ascii_case(&want) {
            let after = b.get(k + want.len()).copied().unwrap_or(0);
            if after == 0 || after == b' ' || after == b'>' || after == b'\t' || after == b'\n' || after == b'\r' {
                return Some(k);
            }
        }
        k += 1;
    }
    None
}

/// The open tag at `i` (a '<' followed by a name): mirror of
/// `uruk_open_tag`'s scanning. Returns the index after the element.
fn open_tag(doc: &mut TplDoc, open: &mut Vec<usize>, markup: &str, i: usize, findings: &mut Vec<String>) -> usize {
    let b = markup.as_bytes();
    let n = b.len();
    let mut j = i + 1;
    let name0 = j;
    while j < n && ident_char(b[j]) {
        j += 1;
    }
    let tag = markup[name0..j].to_ascii_lowercase();
    let mut attrs: Vec<TplAttr> = Vec::new();
    while j < n && b[j] != b'>' && b[j] != b'/' {
        while j < n && (b[j] as char).is_whitespace() {
            j += 1;
        }
        if j >= n || b[j] == b'>' || b[j] == b'/' {
            break;
        }
        let a0 = j;
        while j < n && !(b[j] as char).is_whitespace() && b[j] != b'=' && b[j] != b'>' && b[j] != b'/' {
            j += 1;
        }
        let aname = markup[a0..j].to_string();
        let after = j;
        while j < n && (b[j] as char).is_whitespace() {
            j += 1;
        }
        let mut value: Option<String> = None;
        if j < n && b[j] == b'=' {
            j += 1;
            while j < n && (b[j] as char).is_whitespace() {
                j += 1;
            }
            if j < n && (b[j] == b'\'' || b[j] == b'"') {
                let q = b[j];
                let vs = j + 1;
                let ve = markup[vs..].find(q as char).map(|k| vs + k).unwrap_or(n);
                value = Some(markup[vs..ve.min(n)].to_string());
                j = (ve + 1).min(n);
            } else {
                let v0 = j;
                while j < n && !(b[j] as char).is_whitespace() && b[j] != b'>' {
                    j += 1;
                }
                let v = markup[v0..j].to_string();
                // the renderer's rule: an unquoted value that starts with {
                // and has spaces in it must be quoted
                if v.starts_with('{') && !v.ends_with('}') {
                    findings.push(format!(
                        "{}={} …: an attribute value that starts with {{ and has spaces in it must be quoted ({}=\"{{…}}\")",
                        aname, v, aname
                    ));
                }
                value = Some(v);
            }
        } else {
            j = after;
        }
        if attrs.len() == 64 {
            findings.push(format!("template: <{}> has more than 64 attributes", tag));
            break;
        }
        attrs.push(TplAttr { name: aname, value });
    }
    while j < n && (b[j] as char).is_whitespace() {
        j += 1;
    }
    let mut self_closing = false;
    if j < n && b[j] == b'/' {
        self_closing = true;
        j += 1;
    }
    if j < n && b[j] == b'>' {
        j += 1;
    }
    let parent = *open.last().unwrap();
    let textel = is_textel(&tag) && !self_closing;
    let raw = is_raw(&tag) && !self_closing;
    let mut content = None;
    let mut after = j;
    if textel || raw {
        let close = find_close(markup, j, &tag).unwrap_or(n);
        content = Some(markup[j..close].to_string());
        after = markup[close..].find('>').map(|k| close + k + 1).unwrap_or(n);
    }
    let id = doc.els.len();
    let enclosing_form = if tag == "form" { Some(id) } else { doc.els[parent].enclosing_form };
    doc.els.push(TplEl { tag, attrs, content, kids: Vec::new(), enclosing_form });
    doc.els[parent].kids.push(id);
    if !self_closing && !textel && !raw {
        open.push(id);
    }
    after
}

// ---------------- template checking ----------------

struct TplCx<'a> {
    p: &'a Program,
    /// names shown by the component before the template renders
    shown: Vec<String>,
    /// static types of those shown values, when derivable
    shown_types: HashMap<String, Option<String>>,
    /// actions the component exposes (before the template renders)
    actions: Vec<UrukAction>,
    /// the component's route capture count, when its label is an
    /// unambiguous route handler
    route_captures: Option<usize>,
    /// bare label name → pc (the plan's label table)
    label_pcs: &'a HashMap<String, usize>,
    /// bare label name → inferred boundary contract
    contracts: &'a HashMap<String, UrukLabelContract>,
}

impl<'a> TplCx<'a> {
    fn action(&self, name: &str) -> Option<&UrukAction> {
        self.actions.iter().find(|a| a.name == name)
    }

    /// The action's browser arguments: the parameters past the route's
    /// captures (the host binds captures positionally first). `None` when
    /// the component's page cannot be known statically.
    fn browser_args(&self, a: &UrukAction) -> Option<Vec<String>> {
        self.route_captures.map(|c| a.params.iter().skip(c).cloned().collect())
    }

    fn browser_types(&self, a: &UrukAction) -> Option<Vec<Option<String>>> {
        self.route_captures.map(|c| a.param_types.iter().skip(c).cloned().collect())
    }

    fn control_type(el: &TplEl) -> Option<String> {
        match effective_type(el).as_deref() {
            Some("checkbox") => Some("bool".to_string()),
            Some("number") | Some("range") => Some("number".to_string()),
            _ => Some("str".to_string()),
        }
    }

    fn types_compatible(want: &str, got: &str) -> bool {
        want == got
            || (want == "number" && matches!(got, "int" | "float" | "number"))
            || (want == "float" && matches!(got, "int" | "float" | "number"))
            /* an HTML number control can carry either an integer or a float */
            || (want == "int" && got == "number")
    }

    /// The scalar type of a template expression when it can be derived
    /// without evaluating it.  Unknown types stay `None`; the host still
    /// validates those at runtime.
    fn expr_type(&self, raw: &str) -> Option<String> {
        let s = raw.trim();
        let b = s.as_bytes();
        if b.is_empty() {
            return None;
        }
        if let Some(q) = top_level(s, b'?') {
            let rest = &s[q + 1..];
            let colon = top_level(rest, b':')?;
            let a = self.expr_type(&rest[..colon]);
            let c = self.expr_type(&rest[colon + 1..]);
            return match (a, c) {
                (Some(x), Some(y)) if x == y => Some(x),
                _ => None,
            };
        }
        if b[0] == b'(' && b[b.len() - 1] == b')' {
            return self.expr_type(&s[1..s.len() - 1]);
        }
        if (b[0] == b'\'' || b[0] == b'"') && b.len() >= 2 && b[b.len() - 1] == b[0] {
            return Some("str".to_string());
        }
        if s == "true" || s == "false" {
            return Some("bool".to_string());
        }
        if s == "null" {
            return Some("null".to_string());
        }
        if number_ok(s) {
            return Some(if s.contains(['.', 'e', 'E']) { "float" } else { "int" }.to_string());
        }
        if let Some(lp) = s.bytes().position(|c| c == b'(') {
            if b[b.len() - 1] == b')' {
                let name = &s[..lp];
                let rest = &s[lp + 1..s.len() - 1];
                let mut args = Vec::new();
                if !rest.is_empty() {
                    let mut r = rest;
                    loop {
                        let split = top_level(r, b',');
                        let arg = match split {
                            Some(c) => &r[..c],
                            None => r,
                        };
                        args.push(arg);
                        match split {
                            Some(c) => r = &r[c + 1..],
                            None => break,
                        }
                    }
                }
                let op_type = match name {
                    "format_int" | "format_float" | "to_json" | "uppercase" | "lowercase" | "trim" => Some("str"),
                    "length" => Some("int"),
                    "not" | "eq" | "lt" | "gt" => Some("int"),
                    "add" => {
                        let a = args.first().and_then(|a| self.expr_type(a));
                        let b = args.get(1).and_then(|a| self.expr_type(a));
                        match (a.as_deref(), b.as_deref()) {
                            (Some("str"), Some("str")) => Some("str"),
                            (Some("int"), Some("int")) => Some("int"),
                            (Some("int" | "float" | "number"), Some("int" | "float" | "number")) => Some("number"),
                            _ => None,
                        }
                    }
                    _ => None,
                };
                if op_type.is_some() {
                    return op_type.map(str::to_string);
                }
                if let Some(contract) = self.contracts.get(name) {
                    return contract.result.clone();
                }
                return None;
            }
        }
        if self.shown.contains(&s.to_string()) {
            return self.shown_types.get(s).cloned().flatten();
        }
        None
    }

    fn action_arg_type(&self, doc: &TplDoc, id: usize, arg: &str) -> Option<String> {
        let text = arg.trim();
        if text == "$checked" {
            return Some("bool".to_string());
        }
        if text == "$value" {
            return Self::control_type(&doc.els[id]);
        }
        if (text.starts_with('\'') && text.ends_with('\''))
            || (text.starts_with('"') && text.ends_with('"'))
        {
            return Some("str".to_string());
        }
        if text == "true" || text == "false" {
            return Some("bool".to_string());
        }
        if number_ok(text) {
            return Some(if text.contains(['.', 'e', 'E']) { "float" } else { "int" }.to_string());
        }
        self.shown_types.get(text).cloned().flatten()
    }

    fn check_doc(&self, doc: &TplDoc, events: &mut Vec<UrukEvent>, findings: &mut Vec<String>, dups: &mut Vec<String>) {
        // texts hanging off the virtual root are the top-level text runs
        for (parent, text) in &doc.texts {
            if *parent == 0 {
                for expr in interp_exprs(text) {
                    self.check_expr(&expr, findings);
                }
            }
        }
        for &kid in &doc.els[0].kids {
            self.check_el(doc, kid, events, findings, dups);
        }
    }

    fn check_el(&self, doc: &TplDoc, id: usize, events: &mut Vec<UrukEvent>, findings: &mut Vec<String>, dups: &mut Vec<String>) {
        let el = &doc.els[id];
        // event bindings: `onXxx={…}` / `@xxx='…'` — the renderer matches
        // the lowercase `on` prefix exactly (template.c), then lowercases
        // the event name itself
        let mut seen: Vec<String> = Vec::new();
        for a in &el.attrs {
            let Some(value) = &a.value else { continue };
            let event = event_of(&a.name);
            let Some(event) = event else { continue };
            if seen.contains(&event) {
                // the proposal: "Declare each event once per element" — a
                // rejection, not a finding (no fixture relies on a
                // duplicate binding rendering)
                dups.push(format!(
                    "the element <{}> binds {} twice — declare each event once per element",
                    el.tag, event
                ));
            }
            seen.push(event);
            self.check_event(doc, id, &a.name, value, events, findings);
        }
        // attribute values are interpolation destinations
        for a in &el.attrs {
            if is_event_attr(&a.name) {
                continue;
            }
            if let Some(value) = &a.value {
                for expr in interp_exprs(value) {
                    self.check_expr(&expr, findings);
                }
            }
        }
        // a text element's content is an interpolation destination; a raw
        // one's belongs to the script or stylesheet
        if let Some(content) = &el.content {
            if !is_raw(&el.tag) {
                for expr in interp_exprs(content) {
                    self.check_expr(&expr, findings);
                }
            }
        }
        for (parent, text) in &doc.texts {
            if *parent == id {
                for expr in interp_exprs(text) {
                    self.check_expr(&expr, findings);
                }
            }
        }
        for &kid in &el.kids {
            self.check_el(doc, kid, events, findings, dups);
        }
    }

    /// One declarative event binding: resolve the action against the
    /// component's exposures, the arguments against its browser arguments,
    /// and a form submission against the form's controls (client.js
    /// `run`/`parseAction`).
    fn check_event(
        &self,
        doc: &TplDoc,
        id: usize,
        attr: &str,
        value: &str,
        events: &mut Vec<UrukEvent>,
        findings: &mut Vec<String>,
    ) {
        let expr = unbrace(value);
        let Some((action, args)) = parse_action_expr(&expr) else {
            findings.push(format!(
                "{}={{{}}}: the event expression must be `action` or `action(args)`",
                attr, expr
            ));
            return;
        };
        events.push(UrukEvent {
            event: event_of(attr).unwrap_or_default(),
            action: action.clone(),
            args: args.clone(),
        });
        let Some(a) = self.action(&action) else {
            findings.push(format!(
                "{}={{{}}} is not an action this page exposes (expose it with `{} action` before the template)",
                attr, expr, action
            ));
            return;
        };
        let Some(browser) = self.browser_args(a) else { return };
        let browser_types = self.browser_types(a).unwrap_or_default();
        if !args.is_empty() {
            if args.len() != browser.len() {
                findings.push(format!(
                    "action '{}' takes {} browser argument(s), got {}",
                    action,
                    browser.len(),
                    args.len()
                ));
            }
            for (index, arg) in args.iter().enumerate() {
                if !is_action_arg(arg, &self.shown) {
                    findings.push(format!(
                        "the argument '{}' of {} is not a literal, $value/$checked or a shown value",
                        arg, action
                    ));
                }
                if let (Some(want), Some(got)) = (
                    browser_types.get(index).cloned().flatten(),
                    self.action_arg_type(doc, id, arg),
                ) {
                    if !Self::types_compatible(&want, &got) {
                        findings.push(format!(
                            "argument '{}' of action '{}' has type '{}', expected '{}'",
                            arg, action, got, want
                        ));
                    }
                }
            }
            return;
        }
        // a bare reference: a form (or a submit control inside one) submits
        // its named fields; anything else supplies no arguments
        let el = &doc.els[id];
        let submitish = el.tag == "form"
            || ((el.tag == "button" || el.tag == "input") && effective_type(el).as_deref() == Some("submit"));
        let form = if el.tag == "form" { Some(id) } else { el.enclosing_form.filter(|_| submitish) };
        match form {
            Some(form) => {
                let controls = self.controls(doc, form);
                let browser_types = self.browser_types(a).unwrap_or_default();
                for (index, want) in browser.iter().enumerate() {
                    if !controls.iter().any(|(name, _)| name == want) {
                        findings.push(format!(
                            "the form has no control named '{}' for action '{}' — a form submission binds the action's browser arguments by control name",
                            want, action
                        ));
                    }
                    if let (Some(expected), Some((_, actual))) = (
                        browser_types.get(index).cloned().flatten(),
                        controls.iter().find(|(name, _)| name == want),
                    ) {
                        if let Some(actual) = actual {
                            if !Self::types_compatible(&expected, actual) {
                                findings.push(format!(
                                    "form control '{}' for action '{}' has type '{}', expected '{}'",
                                    want, action, actual, expected
                                ));
                            }
                        }
                    }
                }
                for (name, _) in &controls {
                    if !browser.contains(name) {
                        findings.push(format!("the form's field '{}' is not an argument of action '{}'", name, action));
                    }
                }
                for want in &browser {
                    if controls.iter().filter(|(name, _)| name == want).count() > 1 {
                        findings.push(format!(
                            "two controls named '{}' in the form of action '{}' — the browser would send one and drop the other",
                            want, action
                        ));
                    }
                }
            }
            None => {
                if !browser.is_empty() {
                    findings.push(format!(
                        "a bare {} binding supplies no browser arguments, but action '{}' takes {} browser argument(s)",
                        attr, action, browser.len()
                    ));
                }
            }
        }
    }

    /// The named fields of `form`'s subtree the browser would submit
    /// (client.js `fields`): any named element, minus `__`-prefixed,
    /// disabled, and button/submit/reset controls.
    fn controls(&self, doc: &TplDoc, form: usize) -> Vec<(String, Option<String>)> {
        let mut out = Vec::new();
        let mut stack = vec![form];
        while let Some(id) = stack.pop() {
            let el = &doc.els[id];
            let ty = effective_type(el);
            let skip = el.tag == "button"
                || (el.tag == "input" && matches!(ty.as_deref(), Some("button") | Some("submit") | Some("reset")))
                || el.attrs.iter().any(|a| a.name == "disabled" && a.value.is_none())
                || el.attrs.iter().any(|a| a.name == "name" && a.value.as_deref().map_or(true, |v| v.starts_with("__")));
            if id != form && !skip {
                if let Some(name) = el.attrs.iter().find(|a| a.name == "name").and_then(|a| a.value.clone()) {
                    if !name.contains('{') {
                        out.push((name, Self::control_type(el)));
                    }
                }
            }
            for &kid in el.kids.iter().rev() {
                stack.push(kid);
            }
        }
        out
    }

    /// One `{expr}` interpolation, with the renderer's grammar
    /// (template.c `uruk_eval`): a shown value's name, a literal, a call of
    /// a runtime op or an application label, or a conditional. The finding
    /// text is what the renderer would report for the same request.
    fn check_expr(&self, raw: &str, findings: &mut Vec<String>) {
        let s = raw.trim();
        let b = s.as_bytes();
        let n = b.len();
        if n == 0 {
            findings.push("{: empty expression".to_string());
            return;
        }
        if let Some(q) = top_level(s, b'?') {
            self.check_expr(&s[..q], findings);
            let rest = &s[q + 1..];
            match top_level(rest, b':') {
                None => findings.push(format!("{{{}}}: a conditional needs its `:`", s)),
                Some(c) => {
                    self.check_expr(&rest[..c], findings);
                    self.check_expr(&rest[c + 1..], findings);
                }
            }
            return;
        }
        if b[0] == b'(' && b[n - 1] == b')' {
            return self.check_expr(&s[1..n - 1], findings);
        }
        // literals
        if (b[0] == b'\'' || b[0] == b'"') && n >= 2 && b[n - 1] == b[0] && !s[1..n - 1].contains(b[0] as char) {
            return;
        }
        if s == "true" || s == "false" || s == "null" {
            return;
        }
        if b[0].is_ascii_digit() || (b[0] == b'-' && n > 1 && b[1].is_ascii_digit()) {
            if !number_ok(s) {
                findings.push(format!("{{{}}}: bad number '{}'", s, s));
            }
            return;
        }
        // a call
        if let Some(lp) = s.bytes().position(|c| c == b'(') {
            if b[n - 1] == b')' {
                let name = &s[..lp];
                if !is_ident(name) {
                    findings.push(format!("{{{}}}: '{}' is not a function", s, s));
                    return;
                }
                let rest = &s[lp + 1..n - 1];
                let mut argc = 0usize;
                if !rest.is_empty() {
                    let mut r = rest;
                    loop {
                        let split = top_level(r, b',');
                        let arg = match split {
                            Some(c) => &r[..c],
                            None => r,
                        };
                        self.check_expr(arg, findings);
                        if let Some(contract) = self.contracts.get(name) {
                            if let Some(want) = contract.params.get(argc).and_then(|v| v.clone()) {
                                if want.as_str() != "any" {
                                    if let Some(got) = self.expr_type(arg) {
                                        if !Self::types_compatible(&want, &got) {
                                            findings.push(format!(
                                                "argument '{}' of '{}' has type '{}', expected '{}'",
                                                arg, name, got, want
                                            ));
                                        }
                                    }
                                }
                            }
                        }
                        argc += 1;
                        if argc > 16 {
                            findings.push(format!("{{{}}}: {} takes at most 16 argument(s) in a template", s, name));
                            return;
                        }
                        match split {
                            Some(c) => r = &r[c + 1..],
                            None => break,
                        }
                    }
                }
                if let Some(&want) = TEMPLATE_OPS.iter().find(|(nm, _)| *nm == name).map(|(_, a)| a) {
                    if argc != want {
                        findings.push(format!("{{{}}}: {} takes {} argument(s), got {}", s, name, want, argc));
                    }
                } else if let Some(&pc) = self.label_pcs.get(name) {
                    let want = self.p.param_count(pc);
                    if argc != want {
                        findings.push(format!(
                            "{{{}}}: label '{}' declares {} parameter(s) but the template supplies {}",
                            s, name, want, argc
                        ));
                    }
                } else {
                    findings.push(format!("{{{}}}: unknown function '{}'", s, name));
                }
                return;
            }
        }
        // a shown value's name
        if self.shown.iter().any(|x| x == s) {
            return;
        }
        if s.contains(' ') || s.contains('\t') {
            findings.push(format!(
                "{{{}}}: '{}' is not an expression (a shown value's name, a literal, f(x, y) or c ? a : b)",
                s, s
            ));
        } else {
            findings.push(format!("{{{}}}: '{}' is not a shown value", s, s));
        }
    }
}

/// The first `want` in `s` outside quotes and parentheses (template.c
/// `uruk_top_level`).
fn top_level(s: &str, want: u8) -> Option<usize> {
    let b = s.as_bytes();
    let mut depth = 0i32;
    let mut q = 0u8;
    for (i, &c) in b.iter().enumerate() {
        if q != 0 {
            if c == q {
                q = 0;
            }
            continue;
        }
        if c == b'\'' || c == b'"' {
            q = c;
        } else if c == b'(' {
            depth += 1;
        } else if c == b')' {
            depth -= 1;
        } else if c == want && depth == 0 {
            return Some(i);
        }
    }
    None
}

/// The interpolation expressions of a text or attribute run: `{expr}`,
/// with `{{`/`}}` as the braces themselves (template.c `uruk_interpolate`).
fn interp_exprs(s: &str) -> Vec<String> {
    let b = s.as_bytes();
    let n = b.len();
    let mut out = Vec::new();
    let mut i = 0usize;
    while i < n {
        if b[i] == b'{' && i + 1 < n && b[i + 1] == b'{' {
            i += 2;
            continue;
        }
        if b[i] == b'}' && i + 1 < n && b[i + 1] == b'}' {
            i += 2;
            continue;
        }
        if b[i] == b'{' {
            let mut depth = 0i32;
            let mut q = 0u8;
            let mut close = None;
            for k in i..n {
                let c = b[k];
                if q != 0 {
                    if c == q {
                        q = 0;
                    }
                    continue;
                }
                if c == b'\'' || c == b'"' {
                    q = c;
                } else if c == b'{' {
                    depth += 1;
                } else if c == b'}' {
                    depth -= 1;
                    if depth == 0 {
                        close = Some(k);
                        break;
                    }
                }
            }
            match close {
                Some(k) => {
                    out.push(s[i + 1..k].to_string());
                    i = k + 1;
                }
                None => i += 1, // an unmatched brace is literal text
            }
            continue;
        }
        i += 1;
    }
    out
}

/// `{expr}` / `'expr'` → `expr` (template.c `uruk_unbrace`).
fn unbrace(s: &str) -> String {
    let t = s.trim();
    if t.len() >= 2 && t.starts_with('{') && t.ends_with('}') {
        t[1..t.len() - 1].trim().to_string()
    } else {
        t.to_string()
    }
}

/// The event an attribute binds, if it is an event attribute: the
/// lowercase `on` prefix (the renderer matches it case-sensitively) or
/// `@`, then the event name lowercased.
fn event_of(attr: &str) -> Option<String> {
    if attr.len() > 2 && attr.starts_with("on") {
        return Some(attr[2..].to_ascii_lowercase());
    }
    if attr.len() > 1 && attr.starts_with('@') {
        return Some(attr[1..].to_ascii_lowercase());
    }
    None
}

fn is_event_attr(name: &str) -> bool {
    event_of(name).is_some()
}

/// `action` / `action(args)` (client.js `parseAction`): the name, and the
/// top-level comma-separated argument expressions as written.
fn parse_action_expr(expr: &str) -> Option<(String, Vec<String>)> {
    let s = expr.trim();
    let b = s.as_bytes();
    if b.is_empty() || !(b[0].is_ascii_alphabetic() || b[0] == b'_') {
        return None;
    }
    let mut i = 0usize;
    while i < b.len() && ident_char(b[i]) {
        i += 1;
    }
    let name = s[..i].to_string();
    let rest = s[i..].trim();
    if rest.is_empty() {
        return Some((name, Vec::new()));
    }
    if !(rest.starts_with('(') && rest.ends_with(')')) {
        return None;
    }
    let inner = &rest[1..rest.len() - 1];
    let mut args = Vec::new();
    if !inner.trim().is_empty() {
        let mut r = inner;
        loop {
            let split = top_level(r, b',');
            let arg = match split {
                Some(c) => &r[..c],
                None => r,
            };
            args.push(arg.trim().to_string());
            match split {
                Some(c) => r = &r[c + 1..],
                None => break,
            }
        }
    }
    Some((name, args))
}

/// An explicit action argument the browser can evaluate (client.js
/// `argValue`): `$value`, `$checked`, a quoted literal, a number,
/// true/false/null, or a shown value's name.
fn is_action_arg(arg: &str, shown: &[String]) -> bool {
    let t = arg.trim();
    if t == "$value" || t == "$checked" || t == "true" || t == "false" || t == "null" {
        return true;
    }
    let b = t.as_bytes();
    if b.len() >= 2 && (b[0] == b'\'' || b[0] == b'"') && b[b.len() - 1] == b[0] {
        return true;
    }
    if number_ok(t) {
        return true;
    }
    shown.iter().any(|s| s == t)
}

/// A decimal the renderer's strtod/strtoll would fully consume.
fn number_ok(s: &str) -> bool {
    let t = s.strip_prefix('-').unwrap_or(s);
    if let Some(dot) = t.find('.') {
        let (a, b) = (&t[..dot], &t[dot + 1..]);
        !(a.is_empty() && b.is_empty()) && a.bytes().all(|c| c.is_ascii_digit()) && b.bytes().all(|c| c.is_ascii_digit())
    } else {
        !t.is_empty() && t.bytes().all(|c| c.is_ascii_digit())
    }
}

/// A control's effective type, as the browser reports it (the `type`
/// attribute, lowercased; a button defaults to submit).
fn effective_type(el: &TplEl) -> Option<String> {
    el.attrs
        .iter()
        .find(|a| a.name.eq_ignore_ascii_case("type"))
        .and_then(|a| a.value.as_deref())
        .map(|t| t.to_ascii_lowercase())
        .or_else(|| if el.tag == "button" { Some("submit".to_string()) } else { None })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ast::StructMap;
    use crate::ext::Extensions;
    use crate::front::compile;
    use crate::lex::lex_source;
    use crate::parse::parse_with_ext;
    use crate::sandbox::Caps;

    /// The repo's own extension: the manifest, its ops and fragments. The
    /// registry overlay is thread-local, so parallel tests are safe; the
    /// guard clears it when a test ends, panics included.
    struct ExtGuard;
    impl Drop for ExtGuard {
        fn drop(&mut self) {
            crate::ops::clear_extensions();
        }
    }

    fn load_uruk() -> Extensions {
        let mut exts = Extensions::default();
        let repo = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).parent().unwrap();
        exts.load("uruk", Some(repo)).expect("extensions/uruk/uruk.nkext loads");
        exts
    }

    fn compile_uruk(src: &str) -> Result<Program, Diagnostic> {
        let _g = ExtGuard;
        let exts = load_uruk();
        exts.install();
        let mut structs = StructMap::new();
        let tu = parse_with_ext(
            lex_source(src),
            &mut structs,
            &Caps::unrestricted(),
            Some(&exts),
            &exts.used(&["uruk".to_string()]),
        );
        compile(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs)
    }

    fn plan_of(src: &str) -> UrukPlan {
        compile_uruk(src).expect("the uruk program compiles").uruk.expect("a plan was recorded")
    }

    fn err_of(src: &str) -> Diagnostic {
        compile_uruk(src).err().expect("the program is rejected")
    }

    /// The editor shape of Nmerkar-Uruk.md, small enough to assert on:
    /// a model, a captured route, a shown binding, an exposed action, a
    /// form that submits it, and a label the template can call.
    const EDITOR: &str = "use \"uruk\"\n\
\"Note\" { \"owner\" \"int\" \"text\" \"str\" } model\n\
\"/notes/:id\" editor page\n\
ret serve\n\
\n\
editor: id!\n\
  id \"Note.text\" read text! show\n\
  updateText action\n\
  \"\n\
    <form onSubmit={updateText}>\n\
      <textarea name='draft'>{text}</textarea>\n\
      <button>Save</button>\n\
      <button onClick={updateText($value)}>Set</button>\n\
    </form>\n\
    <p>{isClear(text) ? 'empty' : 'full'}</p>\n\
  \"\n\
  ret html\n\
\n\
isClear: n!\n\
  ret n strict 0 structural_equal bool cast\n\
\n\
updateText: id! draft!\n\
  ret id \"Note.text\" draft write\n";

    // the plan: every site discovered, resolved to its label, with the
    // action's parameters, the form matched, and the label table
    #[test]
    fn the_plan_of_the_editor() {
        let p = plan_of(EDITOR);
        assert_eq!(p.models.len(), 1);
        assert_eq!(p.models[0].name, "Note");
        assert_eq!(p.models[0].fields, vec![("owner".into(), "int".into()), ("text".into(), "str".into())]);
        assert_eq!(p.routes.len(), 1);
        assert_eq!(
            (p.routes[0].pattern.as_str(), p.routes[0].handler.as_deref(), p.routes[0].api, p.routes[0].public),
            ("/notes/:id", Some("main:editor"), false, false)
        );
        assert_eq!(p.routes[0].segments, vec!["notes".to_string(), ":id".to_string()]);
        let acts: Vec<&UrukAction> = p.actions.iter().filter(|a| a.name == "updateText").collect();
        assert_eq!(acts.len(), 1, "{:?}", p.actions);
        assert_eq!((acts[0].label.as_str(), acts[0].arity, acts[0].params.clone()), ("main:updateText", 2, vec!["id".to_string(), "draft".to_string()]));
        assert_eq!(p.shows.iter().map(|s| s.name.as_str()).collect::<Vec<_>>(), vec!["text"]);
        assert_eq!(p.templates.len(), 1, "one html site");
        let t = &p.templates[0];
        // the events, in document order: the form's submission (bare — the
        // form's controls bind the browser arguments) and the button's
        // explicit call ($value)
        assert_eq!(
            (t.events[0].event.as_str(), t.events[0].action.as_str(), t.events[0].args.len()),
            ("submit", "updateText", 0)
        );
        assert_eq!(
            (t.events[1].event.as_str(), t.events[1].action.as_str(), t.events[1].args.clone()),
            ("click", "updateText", vec!["$value".to_string()])
        );
        assert!(t.findings.is_empty(), "the editor's own contract holds: {:?}", t.findings);
        // reads and writes resolved to the model
        assert_eq!(p.reads.iter().map(|r| r.op.as_str()).collect::<Vec<_>>(), vec!["Note.text"]);
        assert_eq!(p.writes.iter().map(|w| w.op.as_str()).collect::<Vec<_>>(), vec!["Note.text"]);
        // the label table: every label of the program, bare-named, with its
        // declared arity (isClear's is a nested label of the editor)
        let names: Vec<(&str, usize)> = p.labels.iter().map(|l| (l.name.as_str(), l.arity)).collect();
        assert!(names.contains(&("editor", 1)), "{:?}", names);
        assert!(names.contains(&("updateText", 2)), "{:?}", names);
        assert!(names.contains(&("isClear", 1)), "{:?}", names);
        assert!(p.labels.iter().all(|l| l.label.starts_with("main:")), "{:?}", p.labels);
    }

    #[test]
    fn supervised_write_grants_are_independent_of_action_parameters() {
        let p = plan_of(
            "use \"uruk\"\n\
             \"Note\" { \"text\" \"str\" \"other\" \"int\" \"active\" \"bool\" } model\n\
             \"/x\" h page\n\
             ret serve\n\
             h:\n\
               persist action\n\
               \"<p>save</p>\" ret html\n\
             persist:\n\
               1 \"Note.text\" \"saved\" write\n\
               'helper consume\n\
               ret\n\
             helper:\n\
               1 \"Note.other\" 2 write\n\
               1 \"Note.active\" true write\n\
               ret 0\n",
        );
        let action = p.actions.iter().find(|a| a.name == "persist").expect("persist action");
        assert_eq!(action.arity, 0);
        assert!(action.param_fields.is_empty());
        assert_eq!(action.write_fields, vec!["Note.active".to_string(), "Note.other".to_string(), "Note.text".to_string()]);
    }

    #[test]
    fn literal_bulk_writes_and_reference_links_have_precise_grants() {
        let p = plan_of(
            "use \"uruk\"\n\
             \"User\" { \"name\" \"str\" } urmodel\n\
             \"Note\" { \"text\" \"str\" \"author\" \"ref:User\" } urmodel\n\
             \"/x\" h urpage\n\
             ret urserve\n\
             h:\n\
               persist uraction\n\
               1 \"Note.text\" urfield consume\n\
               2 \"User.name\" urfield consume\n\
               \"<p>ok</p>\" ret urhtml\n\
             persist:\n\
               1 \"Note.text\" urfield consume\n\
               2 \"User.name\" urfield consume\n\
               [ { \"id\" 2 \"field\" \"User.name\" \"value\" \"Alice\" }\n\
                 { \"id\" 1 \"field\" \"Note.text\" \"value\" \"linked\" } ] urwrites\n\
               1 \"Note.author\" 2 urlink\n\
               ret\n",
        );
        let action = p.actions.iter().find(|a| a.name == "persist").expect("persist action");
        assert_eq!(action.write_fields, vec!["Note.author".to_string(), "Note.text".to_string(), "User.name".to_string()]);
    }

    #[test]
    fn uruk_show_names_are_component_local_across_call_bodies() {
        let p = compile_uruk(
            "use \"uruk\"\n\
             \"Note\" { \"text\" \"str\" } model\n\
             \"/x\" h page\n\
             ret serve\n\
             h:\n\
               1 \"Note.text\" read title! show\n\
               'setTitle consume\n\
               \"<p>{title}</p>\" ret html\n\
             setTitle:\n\
               1 \"Note.text\" read title! show\n\
               ret 0\n",
        )
        .expect("component-local show names compile in separate call bodies");
        assert!(p.uruk.is_some());
    }

    // the dump prints the plan (the `--dump-ir=uruk` surface)
    #[test]
    fn the_dump_prints_the_plan() {
        let p = compile_uruk(EDITOR).unwrap();
        let d = p.dump();
        assert!(d.contains("; uruk plan\n"), "{}", d);
        assert!(d.contains("  Note {owner:int, text:str} L2 F0\n"), "{}", d);
        assert!(d.contains("  /notes/:id -> main:editor page public=0 captures=[id] L3 F0\n"), "{}", d);
        assert!(d.contains("  updateText = main:updateText comp="), "{}", d);
        assert!(d.contains("  event submit -> updateText args=[]\n"), "{}", d);
        assert!(d.contains("  Note.text comp="), "{}", d);
        assert!(d.contains("; uruk labels (bare pc arity label)\n"), "{}", d);
        // and an ordinary program keeps its image
        let mut structs = StructMap::new();
        let tu = crate::parse::parse(lex_source("1 print\nret\n"), &mut structs, &Caps::unrestricted());
        let plain = compile(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs).unwrap();
        assert!(!plain.dump().contains("uruk plan"));
        assert!(plain.uruk.is_none());
    }

    // what the build rejects — each mirrors the host's own rule, so no
    // committed fixture contradicts it
    #[test]
    fn structural_rejections() {
        let cases: Vec<(&str, &str, &str)> = vec![
            (
                "conflicting routes",
                "use \"uruk\"\n\"/x\" a page\n\"/x\" b page\nret serve\na: \"<p>\" ret html\nb: \"<p>\" ret html\n",
                "route '/x' conflicts with '/x'",
            ),
            (
                "a route capturing past the handler's arity",
                "use \"uruk\"\n\"/:a/:b\" h page\nret serve\nh: a!\n  \"<p>\" ret html\n",
                "captures 2 segment(s) but handler main:h declares 1 parameter(s)",
            ),
            (
                "a route that does not start with /",
                "use \"uruk\"\n\"x\" h page\nret serve\nh:\n  \"<p>\" ret html\n",
                "route 'x' must start with /",
            ),
            (
                "the host's own route prefix",
                "use \"uruk\"\n\"/_uruk/x\" h page\nret serve\nh:\n  \"<p>\" ret html\n",
                "/_uruk/ is the host's own prefix",
            ),
            (
                "a model field of an unknown type",
                "use \"uruk\"\n\"M\" { \"f\" \"blob\" } model\nret serve\nh:\n  \"<p>\" ret html\n",
                "field 'f' has unknown type 'blob'",
            ),
            (
                "the implicit key declared as a field",
                "use \"uruk\"\n\"M\" { \"id\" \"int\" } model\nret serve\nh:\n  \"<p>\" ret html\n",
                "'id' is implicit",
            ),
            (
                "an owner field that is not an int",
                "use \"uruk\"\n\"M\" { \"owner\" \"str\" } model\nret serve\nh:\n  \"<p>\" ret html\n",
                "an 'owner' field is an int",
            ),
            (
                "a model registered twice",
                "use \"uruk\"\n\"M\" { \"f\" \"int\" } model\n\"M\" { \"g\" \"int\" } model\nret serve\nh:\n  \"<p>\" ret html\n",
                "model: 'M' is registered twice",
            ),
            (
                "a read of a field the model does not have",
                "use \"uruk\"\n\"M\" { \"f\" \"int\" } model\n\"/x\" h page\nret serve\nh:\n  1 \"M.g\" read v! show\n  \"<p>\" ret html\n",
                "model M has no field 'g'",
            ),
            (
                "a write to an unknown model",
                "use \"uruk\"\n\"M\" { \"f\" \"int\" } model\n\"/x\" h page\nret serve\nh:\n  1 \"M.f\" read v! show\n  \"<p>\" ret html\nact: id!\n  ret id \"Nope.f\" 3 write\n",
                "unknown model 'Nope'",
            ),
            (
                "a route registered after serve",
                "use \"uruk\"\nret serve\n\"/x\" h page\nh:\n  \"<p>\" ret html\n",
                "register routes before `ret serve`",
            ),
            (
                "a show in the top-level flow",
                "use \"uruk\"\n5 x! show\nret serve\n",
                "show: only inside a handler",
            ),
            (
                "an html in the top-level flow",
                "use \"uruk\"\n\"<p>\" ret html\n",
                "html: only inside a handler",
            ),
        ];
        for (name, src, want) in cases {
            let d = err_of(src);
            assert_eq!(d.stage, "uruk", "{name}: stage {:?}", d.stage);
            assert!(d.message.starts_with("uruk: "), "{name}: {}", d.message);
            assert!(d.message.contains(want), "{name}: '{}' lacks '{want}'", d.message);
            assert!(d.line.is_some(), "{name}: a site line is attached");
        }
    }

    // a value shown twice in one component is the proposal's duplicate
    // public name
    #[test]
    fn a_duplicate_public_name_is_rejected() {
        let d = err_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 a! show\n  2 a! show\n  \"<p>{a}\" ret html\n",
        );
        assert!(d.message.contains("'a' is published twice in this component"), "{}", d.message);
        // …but the same name in two components is two bindings, not one
        let p = plan_of(
            "use \"uruk\"\n\"/x\" h page\n\"/y\" g page\nret serve\nh:\n  1 a! show\n  \"<p>{a}\" ret html\ng:\n  2 a! show\n  \"<p>{a}\" ret html\n",
        );
        assert_eq!(p.shows.len(), 2, "{:?}", p.shows);
    }

    // the label table is keyed by the bare name a template writes: two
    // labels sharing one (across translation units) is a broken lookup,
    // and so is an action name held by two different labels
    #[test]
    fn bare_label_name_collisions_are_rejected() {
        let _g = ExtGuard;
        let exts = load_uruk();
        exts.install();
        let mut structs = StructMap::new();
        let caps = Caps::unrestricted();
        let used = exts.used(&["uruk".to_string()]);
        let main = parse_with_ext(
            lex_source("use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  helper action\n  \"<p>\" ret html\nhelper: id!\n  ret\n"),
            &mut structs,
            &caps,
            Some(&exts),
            &used,
        );
        let calls = parse_with_ext(
            lex_source("use \"uruk\"\nhelper: n!\n  ret\n"),
            &mut structs,
            &caps,
            Some(&exts),
            &used,
        );
        let d = compile(vec![main, calls], vec!["main".to_string(), "calls".to_string()], &[false, false], &[], &mut structs)
            .err()
            .expect("two labels named helper");
        assert!(
            d.message.contains("two labels share the template name 'helper' — main:helper and calls:helper"),
            "{}",
            d.message
        );
    }

    // one event twice on the same element (the proposal: "Declare each
    // event once per element") — both spellings of the binding
    #[test]
    fn a_duplicate_event_binding_is_rejected() {
        let d = err_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 a! show\n  \"<button onClick={x} @click={x}>{a}\" ret html\nx: id!\n  ret\n",
        );
        assert!(d.message.contains("binds click twice — declare each event once per element"), "{}", d.message);
    }

    // template-content violations are build diagnostics, with the same
    // source-oriented messages that the renderer previously produced
    #[test]
    fn template_contract_violations_are_rejected() {
        let cases: Vec<(&str, &str, &str)> = vec![
            (
                "an action the page does not expose",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  \"<form onSubmit={put}><button>go</button></form>\" ret html\nput: id!\n  ret\n",
                "onSubmit={put} is not an action this page exposes (expose it with `put action` before the template)",
            ),
            (
                "a value that was not shown",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 a! show\n  \"<p>{nosuch}</p>\" ret html\n",
                "'nosuch' is not a shown value",
            ),
            (
                "a missing named control",
                "use \"uruk\"\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<form onSubmit={put}><input name='other'></form>\" ret html\nput: id! draft!\n  ret\n",
                "the form has no control named 'draft' for action 'put'",
            ),
            (
                "an ambiguous control",
                "use \"uruk\"\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<form onSubmit={put}><input name='draft'><input name='draft'></form>\" ret html\nput: id! draft!\n  ret\n",
                "two controls named 'draft' in the form of action 'put'",
            ),
            (
                "a form field the action does not take",
                "use \"uruk\"\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<form onSubmit={put}><input name='draft'><input name='zzz'></form>\" ret html\nput: id! draft!\n  ret\n",
                "the form's field 'zzz' is not an argument of action 'put'",
            ),
            (
                "an action argument count mismatch",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  put action\n  \"<button onClick='{put(1)}'>go</button>\" ret html\nput: id! draft!\n  ret\n",
                "action 'put' takes 2 browser argument(s), got 1",
            ),
            (
                "an argument that is not a literal, $-operand or shown value",
                "use \"uruk\"\n\"/x/:id\" h page\nret serve\nh: id!\n  1 a! show\n  put action\n  \"<button onClick={put(whatever)}>go</button>\" ret html\nput: id! draft!\n  ret\n",
                "the argument 'whatever' of put is not a literal, $value/$checked or a shown value",
            ),
            (
                "a malformed event expression",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  put action\n  \"<button onClick='{put a b}'>go</button>\" ret html\nput: id!\n  ret\n",
                "the event expression must be `action` or `action(args)`",
            ),
            (
                "an op called with the wrong arity",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 a! show\n  \"<p>{format_int()}</p>\" ret html\n",
                "format_int takes 1 argument(s), got 0",
            ),
            (
                "an unknown function",
                "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 a! show\n  \"<p>{frobnicate(a)}</p>\" ret html\n",
                "unknown function 'frobnicate'",
            ),
        ];
        for (name, src, want) in cases {
            let d = err_of(src);
            assert!(d.message.contains(want), "{name}: diagnostic {:?} lacks '{want}'", d.message);
        }
    }

    // a bare binding outside a form supplies no browser arguments: an
    // action that needs some is reported; the host's own count message
    #[test]
    fn a_bare_binding_outside_a_form() {
        let d = err_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  put action\n  \"<button onClick={put}>go</button>\" ret html\nput: id! draft!\n  ret\n",
        );
        assert!(d.message.contains("a bare onClick binding supplies no browser arguments, but action 'put' takes 2"), "{}", d.message);
        // and an action whose route supplies everything runs bare
        let p = plan_of(
            "use \"uruk\"\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<button onClick={put}>go</button>\" ret html\nput: id!\n  ret\n",
        );
        assert!(p.templates[0].findings.is_empty(), "{:?}", p.templates[0].findings);
    }

    // template expressions: the shown values, the runtime's ops, the
    // program's labels, conditionals and literals all resolve
    #[test]
    fn template_expression_forms() {
        let p = plan_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n\
             1 n! show\n\
             \"<p>{n} {format_int(n)} {gt(n, 3) ? 'many' : 'few'} {'lit'} {true} {null} {3} {-2.5}</p>\" ret html\n\
             isClear: v!\n  ret v\n",
        );
        assert!(p.templates[0].findings.is_empty(), "every form resolves: {:?}", p.templates[0].findings);
        // a label call resolves against the label table, arity included
        let p = plan_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 n! show\n  \"<p>{isClear(n)}</p>\" ret html\nisClear: v!\n  ret\n",
        );
        assert!(p.templates[0].findings.is_empty(), "{:?}", p.templates[0].findings);
        let d = err_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh:\n  1 n! show\n  \"<p>{isClear()}</p>\" ret html\nisClear: v!\n  ret\n",
        );
        assert!(d.message.contains("label 'isClear' declares 1 parameter(s) but the template supplies 0"), "{}", d.message);
    }

    #[test]
    fn action_argument_types_are_checked() {
        let cases = [
            (
                "use \"uruk\"\n\"Note\" { \"owner\" \"int\" \"text\" \"str\" } model\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<form onSubmit={put}><input type='checkbox' name='draft'></form>\" ret html\nput: id! draft!\n  ret id \"Note.text\" draft write\n",
                "type 'bool', expected 'str'",
            ),
            (
                "use \"uruk\"\n\"Note\" { \"owner\" \"int\" \"text\" \"str\" } model\n\"/x/:id\" h page\nret serve\nh: id!\n  put action\n  \"<button onClick={put(true)}>go</button>\" ret html\nput: id! draft!\n  ret id \"Note.text\" draft write\n",
                "type 'bool', expected 'str'",
            ),
        ];
        for (src, want) in cases {
            let d = err_of(src);
            assert!(d.message.contains(want), "{}", d.message);
        }
    }

    // `on`/`job`/`input`/`every` are scoped to files that `use "uruk"`
    // (the manifest declares them now): without the use they are plain
    // variable names everywhere, and with it they are sites this pass
    // tolerates without knowing them — the jobs track can extend the
    // manifest without this file changing
    #[test]
    fn the_jobs_words_are_scoped_to_uruk_files() {
        // no `use "uruk"`: plain names, no plan, no reservation
        let mut structs = StructMap::new();
        let tu = crate::parse::parse(
            lex_source("1 on!\n2 job!\non job add input!\ninput every!\nevery print\nret\n"),
            &mut structs,
            &Caps::unrestricted(),
        );
        let p = compile(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs).expect("plain names compile");
        assert!(p.uruk.is_none());
        // with it: the jobs ops are sites the plan records around — the
        // editor's shape of Nmerkar-Uruk.md's jobs app, unchecked here
        let p = plan_of(
            "use \"uruk\"\n\"/x\" h page\nret serve\nh: id!\n  \"x\" echoin \"default\" on job t!\n  t result r! show\n  \"<p>{r}</p>\" ret html\nechoin:\n  ret input\n",
        );
        assert!(p.shows.iter().any(|s| s.name == "r"), "{:?}", p.shows);
        assert!(p.templates[0].findings.is_empty(), "the pass tolerates the jobs sites: {:?}", p.templates[0].findings);
    }

    // `public` marks the next registration in the same flow, as the host's
    // uruk_next_public does for the next one executed
    #[test]
    fn public_marks_the_next_registration() {
        let p = plan_of(
            "use \"uruk\"\n\"/x\" a page\n\"/y\" b public page\n\"/z\" c page\nret serve\na:\n  \"<p>\" ret html\nb:\n  \"<p>\" ret html\nc:\n  \"<p>\" ret html\n",
        );
        let pubof = |pat: &str| p.routes.iter().find(|r| r.pattern == pat).unwrap().public;
        assert_eq!((pubof("/x"), pubof("/y"), pubof("/z")), (false, true, false), "{:?}", p.routes);
    }

    // a handler or pattern that is not a literal resolves at run time:
    // the plan records what it can and checks nothing it cannot see
    #[test]
    fn dynamic_registrations_are_left_to_the_host() {
        let p = plan_of(
            "use \"uruk\"\n\"M\" { \"f\" \"int\" } model\n\"/x\" h page\nret serve\nh: r!\n\
             r page\n\
             \"<p>\" ret html\n",
        );
        // `r page` re-registers a computed handler at run time: the plan
        // holds the literal site only
        assert_eq!(p.routes.len(), 1, "{:?}", p.routes);
        let d = err_of("use \"uruk\"\n\"M\" { \"f\" \"int\" } model\n\"M\" { \"g\" \"int\" } model\nret serve\n");
        assert!(d.message.contains("registered twice"));
    }
}
