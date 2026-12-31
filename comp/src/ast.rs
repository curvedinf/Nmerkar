use std::collections::{BTreeMap, HashMap};

// ---------------- tokens ----------------
#[derive(Clone, Debug)]
pub struct Import {
    pub name: String,
    pub params: Vec<String>, // may contain "..."
    pub ret: String,
}

// v13 label parameter binding: the label's declared input arity.
#[derive(Clone, Debug)]
pub enum Param {
    Local(String),  // name!  — binds one caller cell to a body-local
    Global(String), // ^name! — binds one caller cell to a global
    Discard,        // _!     — bind and discard one caller cell
}

// v16 packages: `use [name] <string> [policy P] [allow caps] [deny caps]`
#[derive(Clone, Debug, Default, PartialEq)]
pub struct UseSpec {
    pub alias: Option<String>,   // local alias (namespaced via `:` — phase 2)
    pub source: String,          // "curl", "gh:o/r", "gh:o/r@v1.2", "https://…", "path:dir"
    pub policy: Option<String>,  // named policy base for the grant (∅ when absent)
    pub allows: Vec<String>,     // capability patterns added to the base
    pub denies: Vec<String>,     // capability patterns subtracted (deny wins)
}

#[derive(Clone, Debug)]
pub enum Tok {
    Op(&'static str),          // simple opcode with no immediate
    PushI(i64),
    PushBool(bool),              // true/false literal (distinct from int and byte)
    PushF(f64),
    PushS(String),             // STR literal
    Jump(&'static str, String), // CALL/ADDR + label (JMP/JZ/JE removed in v10.1)
    SetV(String),                 // ^x! — global store (v11)
    GetV(String),                 // ^x@ — global fetch (v11)
    LocalSet(String),             // x!  — local store (v11)
    LocalGet(String),             // x@  — local fetch (v11)
    IncLocal(String),             // x++ — local increment by 1
    AddLocal(String),             // x+= — local accumulate from stack
    IncGlobal(String),            // shared x++ — atomic increment by 1
    AddGlobal(String),            // shared x+= — atomic accumulate from stack
    Discard,                      // _! — discard one param slot (label/task bindings only)
    Destr(String, Option<String>),// x# / x#key — destructure bind: positional slot or dict/obj key (v15.1)
    DestrDiscard,                 // _# — discard one slot in a destructure run (v15.1)
    Import(Import),
    ManifestImport(Import), // import from a loaded .ufm manifest (exempt from ffi.import gating)
    Export(String),
    Extern(String),
    Use(UseSpec),                // USE "name" — link -lname + load mods/<name>.ufm; schemed sources are packages
    Mod(String),                 // MOD"name" — translation-unit name
    Pub,                         // PUB — export the next label def globally
    Method(String),              // METHOD TypeName: — register the next label as a method
    Task { name: String, count: Option<i64>, body: Vec<(u32, Tok)> }, // inside WEAVE..RUN; leading body tokens are input bindings
    TaskEnd(String),             // internal: end of task body, holds skip label
    Wrun(Option<String>),        // RUN — schedule the collected tasks; optional terminal task
    WSave,                       // v16: SAVE — end the block and push a Weave value (the struct instance)
    List(Vec<(u32, Tok)>),      // v13: [ expr ... ] list-literal contents (closed); (line, tok)
    Dict(Vec<(u32, Tok)>),      // v13: { key val ... } dict-literal contents (closed); (line, tok)
    MacroDef(String, Vec<(u32, Tok)>),
    StructDef(String, Vec<(String, String)>), // field name, type name
    Sys(usize),                // arity immediate (default 0)
    Ident(String),             // macro invocation site
    LabelDef(String),
    AnonDef,                   // v16: `:` — anonymous label; body = following tokens until its depth-0 ret
    AnonCall,                  // v16: `':` — anonymous label + immediate apply (spread the list below)
    Entry,                     // ENTRY — marks the program entry point (replaces jmp main)
}

// ---------------- parser ----------------
#[derive(Clone, Debug)]
pub enum Ins {
    PushI(i64),
    PushF(f64),
    PushS(usize),
    PushAddr(String),             // v16: bare label name — pushes the label's fn cell (arity + name carried at runtime)
    Simple(&'static str), // maps to a C helper op_*
    For,
    Call(String),
    CallExt(usize),
    Ret,
    SetV(String),
    GetV(String),
    IncLocal(String),             // x++ — placeholder, expanded by the scope pass
    AddLocal(String),             // x+= — placeholder, expanded by the scope pass
    IncGlobal(String),            // shared x++ — placeholder, expanded by the scope pass
    AddGlobal(String),            // shared x+= — placeholder, expanded by the scope pass
    AtomicAdd(String, bool),      // shared x — atomic add; bool: implicit delta 1 (x++)
    Nop,                         // internal: erased by the scope pass rewrite
    Strict,                      // v14.1: compile-time strictness marker (v → v)
    Loose,                       // v14.1: compile-time strictness eraser (v → v)
    LocalSet(String),             // v11: unresolved local store (name)
    LocalGet(String),             // v11: unresolved local fetch (name)
    LocalSetI(usize),             // v11: resolved local store (slot)
    LocalGetI(usize),             // v11: resolved local fetch (slot)
    Extern(String),
    Send,                        // runtime dispatch through the method table
    Weave(Vec<WeaveMeta>),       // schedule a static task DAG, publish results
    Sys(usize),
    Flush,                       // v13: internal — flush the vstack (ret operand start)
    ListStart,                   // v13: internal — save the ds pointer at a list literal start
    DictStart,                   // v13: internal — save the ds pointer at a dict literal start
    ListLit,                     // v13: build a list from the cells above the literal start
    DictLit,                     // v13: build a dict from the cells above the literal start
    // v10 structured control flow (operands on the stack: code addresses)
    If,                          // cond body_addr ->
    IfElse,                      // cond then_addr else_addr ->
    While,                       // cond_addr body_addr ->
    Break,                       // -> (nearest enclosing loop)
    Cont,                        // -> (nearest enclosing loop)
    Goto(String),                // internal: unconditional goto label (weave task skip)
}

/// One instruction with its source position: the unit `Program::ins` holds.
#[derive(Clone, Debug)]
pub struct Instr {
    pub op: Ins,
    /// source line (0 = synthesized)
    pub line: u32,
    /// index into `Program::file_names` (0 in a single-TU program)
    pub file: usize,
    /// The call body (its entry pc) this instruction belongs to — the frame
    /// that owns its local slots; 0 is the top-level flow. Filled by
    /// `front::index` once the program is merged.
    pub body: usize,
    /// On `ListLit` / `DictLit`: the pc of the matching `ListStart` /
    /// `DictStart`. Filled by `front::index`; the backends never rescan.
    pub lit_start: Option<usize>,
    /// On a label's parameter bind (`p!` / `_!`): the guard offset — the
    /// bind pops only when the caller left this many cells below the
    /// invocation (arity − 1 − k). Set at parse time; it travels with the
    /// instruction through merge and compaction.
    pub param_guard: Option<usize>,
    /// Saved-Weave DAG metadata attached to the object-construction
    /// instruction. It is analysis-only: code generation ignores it, and
    /// it travels with the instruction through merge and compaction.
    pub weave: Option<Vec<WeaveMeta>>,
}

impl Ins {
    /// This instruction at a source position.
    pub fn at(self, line: u32, file: usize) -> Instr {
        Instr { op: self, line, file, body: 0, lit_start: None, param_guard: None, weave: None }
    }
}

impl From<Ins> for Instr {
    fn from(op: Ins) -> Self {
        Instr { op, line: 0, file: 0, body: 0, lit_start: None, param_guard: None, weave: None }
    }
}
#[derive(Clone, Debug)]
pub struct WeaveMeta {
    pub name: String,      // task name (also the variable it publishes to)
    pub pc: usize,         // entry instruction pc (resolved at parse time, so
                           // duplicate task names across weaves cannot collide)
    pub inputs: Vec<usize>, // task indices in the same weave
    pub count: i64,        // fanout worker count (1 = ordinary task)
}

pub struct Program {
    /// The program: one record per instruction, each carrying its own source
    /// position. A pass that rewrites the vector cannot separate an
    /// instruction from its line and file — there are no parallel arrays to
    /// keep in lockstep.
    pub ins: Vec<Instr>,
    // What the backends need to know about each label body, keyed by the pc
    // of the body's first instruction (see `LabelMeta`).
    pub label_meta: BTreeMap<usize, LabelMeta>,
    // source file stems, one per translation unit (merge order).
    pub file_names: Vec<String>,
    pub labels: HashMap<String, usize>,
    pub imports: Vec<Import>,
    pub exports: Vec<(String, String)>, // C name, label
    pub externs: Vec<String>,
    pub strings: Vec<String>,
    pub vars: Vec<String>,
    pub uses: Vec<String>,
    pub pkg_uses: Vec<(UseSpec, u32)>, // schemed use sites, pre-resolution (driver resolves; embeddings reject)
    pub modname: Option<String>,
    pub pubs: Vec<String>, // label names marked PUB (exported cross-TU)
    pub methods: Vec<(i64, i64, String)>, // (type key, method name hash, label)
    pub init_pcs: Vec<usize>,
    pub forced_shared: Vec<String>, // instruction offsets of init-TU entry points (auto-thread)
    pub entry_label: Option<String>, // label name of the ENTRY marker (jmp-from-pc0 target)
    /// Labels whose return value the strictness pass found strict, in pc
    /// order (front::strict). Consumed by front::uruk for worker signatures
    /// and weave graph edges; not part of the dump, so ordinary programs
    /// keep their IR image byte-identical. Empty when the program used no
    /// `strict` marker anywhere.
    pub strict_rets: Vec<usize>,
    /// The Uruk build plan (front::uruk) — `None` unless the program uses
    /// an uruk extension op.
    pub uruk: Option<UrukPlan>,
}

// ---------------- Uruk build plan ----------------
// What the Uruk analysis pass (front::uruk) discovered about a program that
// `use "uruk"` — the plan of Nmerkar-Uruk.md "From one call to a durable
// weave" / "Implementation and acceptance": registrations, exposed actions,
// shown bindings, parsed templates, and the label table the native host's
// labels.c consumes (gen emits it as `uf_uruk_ltab`). `None` for every
// program that uses no uruk op, so the plan costs nothing and the IR image
// of an ordinary program is unchanged.

/// One model registration site: `"Note" { "owner" "int" ... } model`.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukModel {
    pub name: String,
    /// `(field, type)` pairs in source order.
    pub fields: Vec<(String, String)>,
    pub line: u32,
    pub file: usize,
}

/// One route registration site: `"/notes/:id" editor page` (or `api`,
/// with `public` in front for anonymous reads).
#[derive(Clone, Debug, PartialEq)]
pub struct UrukRoute {
    pub pattern: String,
    /// The route split on '/' — a `:name` segment captures.
    pub segments: Vec<String>,
    /// The handler's mangled label when the site binds one (a fn-valued
    /// operand cannot be resolved statically and leaves this `None`).
    pub handler: Option<String>,
    pub public: bool,
    /// `true` for `api` (a JSON endpoint), `false` for `page` (HTML).
    pub api: bool,
    pub line: u32,
    pub file: usize,
}

/// One action exposure site: `updateText action` inside a component.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukAction {
    /// The bare name (the label's last `:`-segment) the browser calls.
    pub name: String,
    /// The mangled label.
    pub label: String,
    /// Its entry pc.
    pub pc: usize,
    /// Declared parameter count.
    pub arity: usize,
    /// Declared parameter names, in binding order.
    pub params: Vec<String>,
    /// Static types derived from model writes, when known (`int`, `str`,
    /// `float`, `bool`); `None` means an unconstrained/dynamic parameter.
    pub param_types: Vec<Option<String>>,
    /// The model field that constrains each parameter, when a write makes
    /// that relationship visible to the host (`Note.text`, for example).
    pub param_fields: Vec<Option<String>>,
    /// Every model field this action may write, including writes in static
    /// helper calls. This is an allowlist, not a parameter schema: an action
    /// may write several fields or none, independently of its arity.
    pub write_fields: Vec<String>,
    /// Callable labels and saved-Weave task labels this action may submit.
    /// Empty means no statically known grant; the host fails closed for a
    /// staged job when the action has no matching entry.
    pub jobs: Vec<String>,
    /// The component that exposes it (its handler label's pc; 0 = the
    /// top-level flow, which may not expose one).
    pub comp: usize,
    pub line: u32,
    pub file: usize,
}

/// One published binding: `text! show`.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukShow {
    pub name: String,
    /// The instruction that publishes the value.
    pub pc: usize,
    /// Static type of the shown value, when derivable from its producer.
    pub value_type: Option<String>,
    /// The component that shows it (its handler label's pc).
    pub comp: usize,
    pub line: u32,
    pub file: usize,
}

/// One declarative event binding found in a template:
/// `onSubmit={updateText}` / `@click='clearText()'`.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukEvent {
    /// The event name, lowercased (`submit`, `click`).
    pub event: String,
    /// The action the expression names.
    pub action: String,
    /// The explicit argument expressions, as written (empty for a bare
    /// reference — a form submission then binds the action's browser
    /// arguments by control name).
    pub args: Vec<String>,
}

/// One markup site: `"<form …>" ret html`.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukTemplate {
    /// Index into `Program::strings` (the literal markup). Sites whose
    /// operand is not a literal are not recorded.
    pub string: usize,
    /// The component that renders it (its handler label's pc).
    pub comp: usize,
    /// The event bindings the build found, in document order.
    pub events: Vec<UrukEvent>,
    /// Contract violations the analysis found but did not reject — the same
    /// text the renderer reports per request (an unexposed action, a value
    /// that was not shown, a missing form control). extensions/uruk's
    /// template fixture keeps deliberate render-time failures on these;
    /// flipping them to diagnostics is the remaining milestone-5 step.
    pub findings: Vec<String>,
    pub line: u32,
    pub file: usize,
}

/// One model-field access site: `read`/`write` with a `"Model.field"`
/// operand.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukFieldSite {
    /// The operand as written (`"Note.text"`).
    pub op: String,
    /// The instruction performing the access.
    pub pc: usize,
    /// The component the access sits in (its handler label's pc).
    pub comp: usize,
    pub line: u32,
    pub file: usize,
}

/// One entry of the label table the native host consumes (labels.c): the
/// bare label name a template writes → its code address (pc) and declared
/// arity. Emitted as `uf_uruk_ltab` by gen.
#[derive(Clone, Debug, PartialEq)]
pub struct UrukLabelEntry {
    /// The bare name (the label's last `:`-segment).
    pub name: String,
    /// The mangled label.
    pub label: String,
    pub pc: usize,
    pub arity: usize,
}

/// A statically derived label boundary contract.  `result` is a scalar
/// schema when the label's return type is known; `min`/`max` optionally
/// constrain an integer result (and, for fanout, each element result).
#[derive(Clone, Debug, PartialEq)]
pub struct UrukLabelContract {
    pub label: String,
    pub name: String,
    pub arity: usize,
    pub params: Vec<Option<String>>,
    pub result: Option<String>,
    /// The type required by a consumer, when one is known.  This is separate
    /// from `result`, which is the label's inferred actual return type.
    pub required: Option<String>,
    pub min: Option<i64>,
    pub max: Option<i64>,
    /// Registered worker operations are bounded counts: 0 through
    /// INT32_MAX.  Other labels may deliberately return a full int64.
    pub bounded: bool,
}

/// The Uruk build plan (see the item types).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct UrukPlan {
    pub models: Vec<UrukModel>,
    pub routes: Vec<UrukRoute>,
    pub actions: Vec<UrukAction>,
    pub shows: Vec<UrukShow>,
    pub templates: Vec<UrukTemplate>,
    pub reads: Vec<UrukFieldSite>,
    pub writes: Vec<UrukFieldSite>,
    /// Every non-internal label, in pc order.
    pub labels: Vec<UrukLabelEntry>,
    /// Return and parameter schemas derived for native job/worker boundaries.
    pub contracts: Vec<UrukLabelContract>,
}

/// What the backends need to know about one label body. Every field carries
/// its own presence: a label has parameters only when it declares any, a
/// frame only when it owns one (the top-level flow and every call entry;
/// continuations — if/while/for bodies — share their caller's), and a line
/// or a name only when one was recorded.
#[derive(Clone, Debug, Default)]
pub struct LabelMeta {
    /// Source line of the label definition.
    pub line: Option<u32>,
    /// The name the user wrote, before cross-TU mangling (error sites).
    pub name: Option<String>,
    /// Declared input bindings, in binding order.
    pub params: Vec<Param>,
    /// Frame size in slots, for a body that owns a local frame.
    pub frame: Option<usize>,
    /// Slot names by slot id (`--debug` crash dumps); set with `frame`.
    pub local_names: Vec<String>,
}

impl Program {
    /// An empty program — what the pipeline's first pass fills in.
    pub fn empty() -> Program {
    Program {
        ins: Vec::new(),
        labels: HashMap::new(),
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
        uruk: None,
        label_meta: BTreeMap::new(),
        file_names: Vec::new(),
    }
    }

    /// The label recorded at `pc`, if any.
    pub fn label(&self, pc: usize) -> Option<&LabelMeta> {
        self.label_meta.get(&pc)
    }

    /// The label record at `pc`, created on first use.
    pub fn label_mut(&mut self, pc: usize) -> &mut LabelMeta {
        self.label_meta.entry(pc).or_default()
    }

    /// Record the source line of the label at `pc`.
    pub fn set_label_line(&mut self, pc: usize, line: u32) {
        self.label_mut(pc).line = Some(line);
    }

    /// The parameters the label at `pc` declares — `Some` only when it
    /// declares any.
    pub fn params_of(&self, pc: usize) -> Option<&[Param]> {
        self.label(pc).filter(|m| !m.params.is_empty()).map(|m| m.params.as_slice())
    }

    /// How many parameters the label at `pc` declares (0 when none).
    pub fn param_count(&self, pc: usize) -> usize {
        self.params_of(pc).map_or(0, |ps| ps.len())
    }

    /// `(pc, record)` of every label that declares parameters, in pc order.
    pub fn labels_with_params(&self) -> impl Iterator<Item = (usize, &LabelMeta)> {
        self.label_meta.iter().filter(|(_, m)| !m.params.is_empty()).map(|(pc, m)| (*pc, m))
    }

    /// Frame size of the body at `pc` when it owns a local frame.
    pub fn frame_opt(&self, pc: usize) -> Option<usize> {
        self.label(pc).and_then(|m| m.frame)
    }

    /// Frame size of the body at `pc` (0 when it owns no frame).
    pub fn frame_size(&self, pc: usize) -> usize {
        self.frame_opt(pc).unwrap_or(0)
    }

    /// Does any body own a local frame?
    pub fn has_frames(&self) -> bool {
        self.label_meta.values().any(|m| m.frame.is_some())
    }

    /// `(pc, frame size)` of every body that owns a frame, in pc order.
    pub fn frames(&self) -> impl Iterator<Item = (usize, usize)> + '_ {
        self.label_meta.iter().filter_map(|(pc, m)| m.frame.map(|n| (*pc, n)))
    }

    /// Slot names of the frame at `pc` (`Some` only when it owns a frame).
    pub fn local_names_of(&self, pc: usize) -> Option<&[String]> {
        self.label(pc).filter(|m| m.frame.is_some()).map(|m| m.local_names.as_slice())
    }

    /// `(pc, slot names)` of every body that owns a frame, in pc order.
    pub fn local_names(&self) -> impl Iterator<Item = (usize, &[String])> {
        self.label_meta.iter().filter_map(|(pc, m)| m.frame.map(|_| (*pc, m.local_names.as_slice())))
    }

    /// Source line of the label at `pc`, when one was recorded.
    pub fn line_opt(&self, pc: usize) -> Option<u32> {
        self.label(pc).and_then(|m| m.line)
    }

    /// Source line of the label at `pc` (0 when none was recorded).
    pub fn line_of(&self, pc: usize) -> u32 {
        self.line_opt(pc).unwrap_or(0)
    }

    /// The name the user wrote for the label at `pc`.
    pub fn name_opt(&self, pc: usize) -> Option<String> {
        self.label(pc).and_then(|m| m.name.clone())
    }

    /// The instructions alone, in order — the view most passes read.
    pub fn ops(&self) -> impl Iterator<Item = &Ins> {
        self.ins.iter().map(|r| &r.op)
    }

    /// The instruction at `i`, if it exists.
    pub fn op(&self, i: usize) -> Option<&Ins> {
        self.ins.get(i).map(|r| &r.op)
    }

    /// A stable text image of the program: the front end's regression oracle
    /// (`nk --dump-ir`, `comp/tests/emit_snapshot.sh --ir`). Every map is
    /// printed in sorted key order, so the text never depends on hash order.
    pub fn dump(&self) -> String {
        fn sorted_keys<K: Ord + Clone, V>(m: &HashMap<K, V>) -> Vec<K> {
            let mut ks: Vec<K> = m.keys().cloned().collect();
            ks.sort();
            ks
        }
        let mut o = String::new();
        o.push_str(&format!(
            "; {} instruction(s), {} string(s), file(s) {:?}\n",
            self.ins.len(),
            self.strings.len(),
            self.file_names
        ));
        for (i, r) in self.ins.iter().enumerate() {
            o.push_str(&format!("{:5} L{:<4} F{} {:?}\n", i, r.line, r.file, r.op));
        }
        o.push_str("; labels (pc name)\n");
        for n in sorted_keys(&self.labels) {
            o.push_str(&format!("{} {}\n", self.labels[&n], n));
        }
        for (what, items) in [
            ("vars", self.vars.iter().map(String::as_str).collect::<Vec<_>>()),
            ("externs", self.externs.iter().map(String::as_str).collect::<Vec<_>>()),
            ("uses", self.uses.iter().map(String::as_str).collect::<Vec<_>>()),
            ("pubs", self.pubs.iter().map(String::as_str).collect::<Vec<_>>()),
        ] {
            o.push_str(&format!("; {what}\n"));
            for it in items {
                o.push_str(&format!("  {}\n", it));
            }
        }
        o.push_str("; strings\n");
        for (i, s) in self.strings.iter().enumerate() {
            o.push_str(&format!("  {} {:?}\n", i, s));
        }
        o.push_str("; imports\n");
        for im in &self.imports {
            o.push_str(&format!("  {:?}\n", im));
        }
        o.push_str("; exports (cname label)\n");
        for (c, l) in &self.exports {
            o.push_str(&format!("  {} {}\n", c, l));
        }
        o.push_str("; package uses\n");
        for (u, line) in &self.pkg_uses {
            o.push_str(&format!("  L{} {:?}\n", line, u));
        }
        o.push_str(&format!("; modname {:?}, entry_label {:?}\n", self.modname, self.entry_label));
        o.push_str("; methods (type key, selector hash, label)\n");
        for (tk, mh, l) in &self.methods {
            o.push_str(&format!("  {} {} {}\n", tk, mh, l));
        }
        o.push_str(&format!("; init_pcs {:?}\n", self.init_pcs));
        o.push_str(&format!("; forced_shared {:?}\n", self.forced_shared));
        // (section order is part of the image: local_counts, label_params,
        // param_pcs, label_lines, label_names, local_names)
        let present: Vec<(usize, &LabelMeta)> = self.label_meta.iter().map(|(pc, m)| (*pc, m)).collect();
        o.push_str("; local_counts\n");
        for (pc, m) in &present {
            if let Some(n) = m.frame {
                o.push_str(&format!("  {} {}\n", pc, n));
            }
        }
        o.push_str("; label_params\n");
        for (pc, m) in &present {
            if !m.params.is_empty() {
                o.push_str(&format!("  {} {:?}\n", pc, m.params));
            }
        }
        o.push_str("; param_pcs\n");
        // a param bind's guard offset lives on its instruction record
        for (pc, r) in self.ins.iter().enumerate() {
            if let Some(off) = r.param_guard {
                o.push_str(&format!("  {} {}\n", pc, off));
            }
        }
        o.push_str("; label_lines\n");
        for (pc, m) in &present {
            if let Some(line) = m.line {
                o.push_str(&format!("  {} {}\n", pc, line));
            }
        }
        o.push_str("; label_names\n");
        for (pc, m) in &present {
            if let Some(n) = &m.name {
                o.push_str(&format!("  {} {:?}\n", pc, n));
            }
        }
        o.push_str("; local_names\n");
        for (pc, m) in &present {
            if m.frame.is_some() {
                o.push_str(&format!("  {} {:?}\n", pc, m.local_names));
            }
        }
        // The Uruk build plan (front::uruk) — present only when the program
        // used an uruk extension op, so ordinary programs keep this image.
        if let Some(plan) = &self.uruk {
            o.push_str("; uruk plan\n");
            o.push_str("; models\n");
            for m in &plan.models {
                o.push_str(&format!(
                    "  {} {{{}}} L{} F{}\n",
                    m.name,
                    m.fields.iter().map(|(f, t)| format!("{}:{}", f, t)).collect::<Vec<_>>().join(", "),
                    m.line,
                    m.file
                ));
            }
            o.push_str("; routes\n");
            for r in &plan.routes {
                o.push_str(&format!(
                    "  {} -> {} {} public={} captures=[{}] L{} F{}\n",
                    r.pattern,
                    r.handler.as_deref().unwrap_or("?"),
                    if r.api { "api" } else { "page" },
                    r.public as u8,
                    r.segments.iter().filter(|s| s.starts_with(':')).map(|s| &s[1..]).collect::<Vec<_>>().join(","),
                    r.line,
                    r.file
                ));
            }
            o.push_str("; actions\n");
            for a in &plan.actions {
                o.push_str(&format!(
                    "  {} = {} comp={} arity={} params=[{}] L{} F{}\n",
                    a.name,
                    a.label,
                    a.comp,
                    a.arity,
                    a.params.join(", "),
                    a.line,
                    a.file
                ));
            }
            o.push_str("; shows\n");
            for s in &plan.shows {
                o.push_str(&format!("  {} comp={} L{} F{}\n", s.name, s.comp, s.line, s.file));
            }
            o.push_str("; templates\n");
            for t in &plan.templates {
                o.push_str(&format!("  string={} comp={} L{} F{}\n", t.string, t.comp, t.line, t.file));
                for e in &t.events {
                    o.push_str(&format!(
                        "  event {} -> {} args=[{}]\n",
                        e.event,
                        e.action,
                        e.args.iter().map(|a| format!("{:?}", a)).collect::<Vec<_>>().join(", ")
                    ));
                }
                for f in &t.findings {
                    o.push_str(&format!("  finding: {}\n", f));
                }
            }
            o.push_str("; reads\n");
            for s in &plan.reads {
                o.push_str(&format!("  {} comp={} L{} F{}\n", s.op, s.comp, s.line, s.file));
            }
            o.push_str("; writes\n");
            for s in &plan.writes {
                o.push_str(&format!("  {} comp={} L{} F{}\n", s.op, s.comp, s.line, s.file));
            }
            o.push_str("; uruk labels (bare pc arity label)\n");
            for l in &plan.labels {
                o.push_str(&format!("  {} {} {} {}\n", l.name, l.pc, l.arity, l.label));
            }
            o.push_str("; uruk contracts\n");
            for c in &plan.contracts {
                o.push_str(&format!("  {} params=[{}] result={} required={} range=[{},{}]\n",
                    c.label,
                    c.params.iter().map(|p| p.as_deref().unwrap_or("?")).collect::<Vec<_>>().join(","),
                    c.result.as_deref().unwrap_or("?"), c.required.as_deref().unwrap_or("?"),
                    c.min.map(|v| v.to_string()).unwrap_or_else(|| "?".into()),
                    c.max.map(|v| v.to_string()).unwrap_or_else(|| "?".into())));
            }
        }
        o
    }
}

// struct layouts: field name -> offset, total size, struct id. Shared across
// TUs and manifests (structs are global; labels/vars/macros are file-local).
pub type StructMap = HashMap<String, (Vec<(String, i64)>, i64, i64)>;
