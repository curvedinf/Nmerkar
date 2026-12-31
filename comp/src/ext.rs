//! Extensions: ops declared outside the compiler.
//!
//! An extension is one file, `<name>.nkext`, found on the search path:
//! `extensions/` walking up from the input file, then `./extensions`,
//! `~/.nk/extensions`, then each `$NKEXTPATH` directory (as
//! `<dir>/<name>.nkext` or `<dir>/<name>/<name>.nkext`). `use "name"` loads
//! it: the manifest declares each op — the same facts [`OpDef`] holds for a
//! core op — and carries the op's implementations as C and JS fragments.
//! The compiler inlines the C after the runtime and the JS inside it, so a
//! fragment is compiled into the program with all of the runtime's internals
//! in reach. Nothing here is an object file or loaded at run time.
//!
//! Spelling: a `use`d extension's ops are words of that file. The bare name
//! is first-come-first-served among the file's extensions (in `use` order);
//! every op is also spelled `ext.name`. A core op name cannot be declared.
//! Both encodings write the same ASCII word.

use crate::diag::Diagnostic;
use crate::ops::OpDef;
use crate::sandbox::CAP_NAMES;
use std::path::{Path, PathBuf};

/// One op an extension declares.
pub struct ExtOp {
    pub ext: String,
    /// The source word (bare spelling).
    pub name: String,
    /// `op_<ext>_<name>`, or the manifest's explicit `helper=` identifier:
    /// the function the C and JS fragments define.
    pub helper: String,
    /// Leaked to `'static` so the registry overlay can hand out the same
    /// row type the core table does. The compiler is a batch process; the
    /// wasm build loads nothing from disk.
    pub def: &'static OpDef,
    /// Indices into [`CAP_NAMES`] the runtime gate checks (empty = ungated;
    /// `fs.mmap` is both file capabilities).
    pub cap_idx: Vec<usize>,
    /// `push-source-name`: the compiler pushes the name of the variable the
    /// preceding instruction stored or loaded, as a string operand.
    pub source_name: bool,
}

/// A loaded extension.
pub struct Extension {
    pub name: String,
    pub path: PathBuf,
    /// `link` directives: `-l<lib>` each.
    pub links: Vec<String>,
    /// `asset <name> <file>`: (name, bytes) — the compiler embeds each as a C
    /// string `uf_ext_asset_<name>[]` at the top of the C fragment.
    pub assets: Vec<(String, Vec<u8>)>,
    pub ops: Vec<ExtOp>,
    /// The C fragment, inlined after the runtime.
    pub c: String,
    /// The JS fragment, inlined inside the runtime closure.
    pub js: String,
    /// The manifest as read: the compiled-program cache keys on it.
    pub text: String,
}

/// Every extension loaded for the program being compiled, in load order.
#[derive(Default)]
pub struct Extensions {
    pub list: Vec<Extension>,
}

fn leak(s: String) -> &'static str {
    // `String::leak` is newer than the oldest supported Rust toolchain.
    // Box::leak has the same ‘never freed’ contract and is stable since 1.26.
    Box::leak(s.into_boxed_str())
}

fn err(line: Option<u32>, msg: String) -> Diagnostic {
    Diagnostic::user("ext", line, msg)
}

impl Extensions {
    pub fn is_empty(&self) -> bool {
        self.list.is_empty()
    }

    pub fn index_of(&self, name: &str) -> Option<usize> {
        self.list.iter().position(|e| e.name == name)
    }

    /// Locate `<name>.nkext` for a program at `base`.
    pub fn find(name: &str, base: Option<&Path>) -> Option<PathBuf> {
        let rel = [format!("{}.nkext", name), format!("{}/{}.nkext", name, name)];
        let mut candidates: Vec<PathBuf> = Vec::new();
        if let Some(b) = base {
            let mut dir = if b.is_file() { b.parent() } else { Some(b) };
            while let Some(d) = dir {
                for r in &rel {
                    candidates.push(d.join("extensions").join(r));
                }
                dir = d.parent();
            }
        }
        for r in &rel {
            candidates.push(PathBuf::from("extensions").join(r));
        }
        if let Ok(home) = std::env::var("HOME") {
            let root = PathBuf::from(format!("{}/.nk/extensions", home));
            for r in &rel {
                candidates.push(root.join(r));
            }
        }
        if let Ok(paths) = std::env::var("NKEXTPATH") {
            for dir in paths.split(':').filter(|d| !d.is_empty()) {
                for r in &rel {
                    candidates.push(Path::new(dir).join(r));
                }
            }
        }
        candidates.into_iter().find(|c| c.is_file())
    }

    /// Load `name` unless already loaded. `Ok(())` without loading when no
    /// manifest exists: the caller then falls back to the `.ufm` search.
    pub fn load(&mut self, name: &str, base: Option<&Path>) -> Result<(), Diagnostic> {
        if self.index_of(name).is_some() {
            return Ok(());
        }
        if !valid_ext_name(name) {
            return Err(err(None, format!("extension name '{}' is not an identifier (letters, digits, `_`; not starting with a digit)", name)));
        }
        let Some(path) = Self::find(name, base) else { return Ok(()) };
        let text = std::fs::read_to_string(&path)
            .map_err(|e| err(None, format!("cannot read extension {}: {}", path.display(), e)))?;
        let ext = parse_manifest(name, &path, &text)?;
        self.list.push(ext);
        Ok(())
    }

    /// The extensions a file `use`s, in its `use` order.
    pub fn used(&self, names: &[String]) -> Vec<usize> {
        let mut out: Vec<usize> = Vec::new();
        for n in names {
            if let Some(i) = self.index_of(n) {
                if !out.contains(&i) {
                    out.push(i);
                }
            }
        }
        out
    }

    /// The op a source word denotes in a file that `use`s `tu` (indices
    /// into [`Self::list`], in `use` order): `ext.name`, or a bare name
    /// from the first of the file's extensions to declare it.
    pub fn lookup(&self, tu: &[usize], word: &str) -> Option<&ExtOp> {
        if let Some((ext, op)) = word.split_once('.') {
            let xi = tu.iter().copied().find(|&i| self.list[i].name == ext)?;
            return self.list[xi].ops.iter().find(|o| o.name == op);
        }
        tu.iter()
            .filter_map(|&i| self.list[i].ops.iter().find(|o| o.name == word))
            .next()
    }

    /// The extension that declares `word` anywhere, whatever the file uses
    /// (for the "not `use`d here" diagnostic).
    pub fn lookup_any(&self, word: &str) -> Option<&ExtOp> {
        self.list
            .iter()
            .flat_map(|e| e.ops.iter().map(move |o| (e, o)))
            .find(|(e, o)| word == o.name || word == format!("{}.{}", e.name, o.name))
            .map(|(_, o)| o)
    }

    /// Publish every loaded op to the registry (`ops::by_helper`).
    pub fn install(&self) {
        crate::ops::set_extensions(self.list.iter().flat_map(|e| e.ops.iter().map(|o| o.def)).collect());
        SOURCE_NAME_OPS.with(|r| *r.borrow_mut() = self.list.iter().flat_map(|e| e.ops.iter().filter(|o| o.source_name).map(|o| o.helper.clone())).collect());
    }

    /// The C fragments, in load order, for the emitted program: each
    /// extension's assets as C strings, then its fragment.
    pub fn c_text(&self) -> String {
        let mut s = String::new();
        for e in &self.list {
            if e.c.is_empty() {
                continue;
            }
            s.push_str(&format!("/* ==== extension: {} ==== */\n", e.name));
            for (name, bytes) in &e.assets {
                s.push_str(&format!("static const char uf_ext_asset_{}[] = \"{}\";\n", name, c_string(bytes)));
            }
            s.push_str(&e.c);
        }
        s
    }

    /// The JS fragments and the runtime-table entries that register them.
    /// Empty when no loaded extension has a JS fragment.
    pub fn js_text(&self) -> (String, String) {
        let mut funcs = String::new();
        let mut table = String::new();
        for e in &self.list {
            if e.js.is_empty() {
                continue;
            }
            funcs.push_str(&format!("/* ==== extension: {} ==== */\n", e.name));
            funcs.push_str(&e.js);
            for op in &e.ops {
                if op.def.js {
                    table.push_str(&format!("    {}: {},\n", op.helper, op.helper));
                }
            }
        }
        (funcs, table)
    }
}

thread_local! {
    /// The ops declared `push-source-name` by the loaded extensions.
    static SOURCE_NAME_OPS: std::cell::RefCell<Vec<String>> = std::cell::RefCell::new(Vec::new());
}

/// Does this extension op take the name of the variable the preceding
/// instruction stored or loaded (`push-source-name`)? Set by `install`.
pub fn takes_source_name(helper: &str) -> bool {
    SOURCE_NAME_OPS.with(|r| r.borrow().iter().any(|h| h == helper))
}

/// A C string literal body for `bytes` (no surrounding quotes).
fn c_string(bytes: &[u8]) -> String {
    let mut o = String::new();
    for &b in bytes {
        match b {
            b'"' => o.push_str("\\\""),
            b'\\' => o.push_str("\\\\"),
            b'\n' => o.push_str("\\n"),
            b'\t' => o.push_str("\\t"),
            b'\r' => o.push_str("\\r"),
            0x20..=0x7e => o.push(b as char),
            _ => o.push_str(&format!("\\{:03o}", b)),
        }
    }
    o
}

fn valid_ext_name(name: &str) -> bool {
    let mut cs = name.chars();
    matches!(cs.next(), Some(c) if c.is_ascii_alphabetic() || c == '_')
        && cs.all(|c| c.is_ascii_alphanumeric() || c == '_')
}

fn valid_op_name(name: &str) -> bool {
    valid_ext_name(name)
}

/// Is `name` already a core op's word (either table spelling)?
fn is_core_word(name: &str) -> bool {
    (0..crate::lex::OP_NAMES.len()).any(|i| {
        crate::lex::OP_NAMES[i] == name || crate::lex::text_mnemonic(i) == name
    })
}

/// Tracks brace depth through a C or JS fragment line by line, skipping
/// string and character literals and both comment forms, so a fragment
/// ends at the brace that closed its `c{` / `js{` opener and not at a
/// function's own closing brace.
#[derive(Default)]
struct FragmentScan {
    depth: usize,
    block_comment: bool,
    template: bool,
}

impl FragmentScan {
    /// Feed one line. `Some(col)` = the column of the brace that closed the
    /// fragment's opener.
    fn line(&mut self, raw: &str) -> Option<usize> {
        let b: Vec<char> = raw.chars().collect();
        let mut i = 0usize;
        while i < b.len() {
            let ch = b[i];
            if self.block_comment {
                if ch == '*' && b.get(i + 1) == Some(&'/') {
                    self.block_comment = false;
                    i += 2;
                    continue;
                }
                i += 1;
                continue;
            }
            if self.template {
                if ch == '\\' {
                    i += 2;
                    continue;
                }
                if ch == '`' {
                    self.template = false;
                }
                i += 1;
                continue;
            }
            match ch {
                '/' if b.get(i + 1) == Some(&'/') => break,
                '/' if b.get(i + 1) == Some(&'*') => {
                    self.block_comment = true;
                    i += 2;
                    continue;
                }
                '"' | '\'' => {
                    let q = ch;
                    i += 1;
                    while i < b.len() && b[i] != q {
                        i += if b[i] == '\\' { 2 } else { 1 };
                    }
                }
                '`' => self.template = true,
                '{' => self.depth += 1,
                '}' => {
                    self.depth -= 1;
                    if self.depth == 0 {
                        return Some(i);
                    }
                }
                _ => {}
            }
            i += 1;
        }
        None
    }
}

impl FragmentScan {
    fn opening() -> Self {
        FragmentScan { depth: 1, block_comment: false, template: false }
    }
}

/// Cut a `;` comment that is not inside a quoted string.
fn strip_comment(line: &str) -> &str {
    let mut in_q = false;
    for (i, c) in line.char_indices() {
        match c {
            '"' => in_q = !in_q,
            ';' if !in_q => return &line[..i],
            _ => {}
        }
    }
    line
}

struct OpSpec {
    name: String,
    helper: Option<String>,
    source_name: bool,
    effect: Option<(i64, i64)>,
    cap: Option<String>,
    coercing: bool,
    callback: Option<(i64, Vec<(usize, i64)>)>,
    callback_name: Option<String>,
    callback_op: bool,
    js_no: bool,
    usage: String,
    line: u32,
}

fn parse_op(rest: &str, line: u32) -> Result<OpSpec, Diagnostic> {
    let mut it = rest.split_whitespace();
    let name = it.next().unwrap_or("").to_string();
    if name.is_empty() || !valid_op_name(&name) {
        return Err(err(Some(line), format!("op: expected a name, got {:?}", name)));
    }
    let pops = it.next().unwrap_or("");
    let pushes = it.next().unwrap_or("");
    let parse_n = |s: &str, what: &str| -> Result<Option<i64>, Diagnostic> {
        if s == "?" {
            return Ok(None);
        }
        s.parse::<i64>().map(Some).map_err(|_| err(Some(line), format!("op {}: {} must be an integer or `?` (dynamic), got {:?}", name, what, s)))
    };
    let pops = parse_n(&pops, "pops")?;
    let pushes = parse_n(&pushes, "pushes")?;
    let mut spec = OpSpec {
        name,
        helper: None,
        source_name: false,
        effect: match (pops, pushes) {
            (Some(a), Some(b)) => Some((a, b)),
            _ => None,
        },
        cap: None,
        coercing: false,
        callback: None,
        callback_name: None,
        callback_op: false,
        js_no: false,
        usage: String::new(),
        line,
    };
    while let Some(tok) = it.next() {
        match tok {
            "coercing" => spec.coercing = true,
            "callback-op" => spec.callback_op = true,
            "push-source-name" => spec.source_name = true,
            "js=no" => spec.js_no = true,
            "usage" => {
                let text: String = it.by_ref().collect::<Vec<_>>().join(" ");
                if text.len() < 2 || !text.starts_with('"') || !text.ends_with('"') {
                    return Err(err(Some(line), format!("op {}: usage takes a double-quoted line, got {:?}", spec.name, text)));
                }
                spec.usage = text[1..text.len() - 1].to_string();
                break;
            }
            _ => {
                let (k, v) = tok.split_once('=').unwrap_or_else(|| (tok, ""));
                match k {
                    "helper" => {
                        if v.is_empty() || !v.chars().all(|c| c.is_ascii_alphanumeric() || c == '_') {
                            return Err(err(Some(line), format!("op {}: helper must be a C identifier", spec.name)));
                        }
                        spec.helper = Some(v.to_string());
                    }
                    "cap" => {
                        if v != "fs.mmap" && !CAP_NAMES.contains(&v) {
                            return Err(err(Some(line), format!("op {}: unknown capability `{}` — one of {} or fs.mmap", spec.name, v, CAP_NAMES.join(", "))));
                        }
                        spec.cap = Some(v.to_string());
                    }
                    "callback" => {
                        // <total pops>:<slot>:<pushes>[:<slot>:<pushes>...]
                        let mut parts = v.split(':');
                        let total: i64 = parts.next().unwrap_or("").parse().map_err(|_| err(Some(line), format!("op {}: callback starts with its total pops", spec.name)))?;
                        let mut slots = Vec::new();
                        while let Some(s) = parts.next() {
                            let n: i64 = parts.next().unwrap_or("").parse().map_err(|_| err(Some(line), format!("op {}: callback slots are `<slot>:<pushes>` pairs", spec.name)))?;
                            slots.push((s.parse::<usize>().map_err(|_| err(Some(line), format!("op {}: callback slot index must be a non-negative integer", spec.name)))?, n));
                        }
                        spec.callback = Some((total, slots));
                    }
                    "callback-name" if !v.is_empty() => spec.callback_name = Some(v.to_string()),
                    _ => return Err(err(Some(line), format!("op {}: unknown flag `{}`", spec.name, tok))),
                }
            }
        }
    }
    Ok(spec)
}

fn parse_manifest(name: &str, path: &Path, text: &str) -> Result<Extension, Diagnostic> {
    let mut links: Vec<String> = Vec::new();
    let mut specs: Vec<OpSpec> = Vec::new();
    let mut c = String::new();
    let mut js = String::new();
    let mut assets: Vec<(String, Vec<u8>)> = Vec::new();
    // `c <file>` / `js <file>` / `asset` paths are relative to the manifest
    let mdir = path.parent().map(Path::to_path_buf).unwrap_or_default();
    let lines: Vec<&str> = text.lines().collect();
    let mut n = 0usize;
    while n < lines.len() {
        let line_no = (n + 1) as u32;
        let t = lines[n].trim_end();
        let line = strip_comment(t).trim();
        if line.is_empty() {
            n += 1;
            continue;
        }
        if line == "c{" || line == "js{" {
            // a fragment runs to the brace that closes this one, however
            // many functions it contains
            let is_c = line == "c{";
            let mut scan = FragmentScan::opening();
            let mut body = String::new();
            let mut closed = false;
            while !closed {
                n += 1;
                let Some(raw) = lines.get(n) else { break };
                let raw = raw.trim_end();
                match scan.line(raw) {
                    Some(end) => {
                        body.push_str(&raw[..end]);
                        let rest = strip_comment(&raw[end + 1..]).trim();
                        if !rest.is_empty() {
                            return Err(err(Some((n + 1) as u32), format!("text after the closing brace of a {}{{ }} fragment: {:?}", if is_c { "c" } else { "js" }, rest)));
                        }
                        closed = true;
                    }
                    None => {
                        body.push_str(raw);
                    }
                }
                body.push('\n');
            }
            if !closed {
                return Err(err(Some(line_no), format!("extension {}: unterminated {}{{ }} fragment", name, if is_c { "c" } else { "js" })));
            }
            if is_c {
                c.push_str(&body);
            } else {
                js.push_str(&body);
            }
            n += 1;
            continue;
        }
        let (dir, rest) = line.split_once(char::is_whitespace).unwrap_or((line, ""));
        let rest = rest.trim();
        match dir {
            "link" => {
                let lib = rest.split_whitespace().next().unwrap_or("");
                if lib.is_empty() || !lib.chars().all(|ch| ch.is_ascii_alphanumeric() || ch == '_' || ch == '-' || ch == '.') {
                    return Err(err(Some(line_no), format!("link: expected a library name, got {:?}", rest)));
                }
                links.push(lib.to_string());
            }
            "op" => specs.push(parse_op(rest, line_no)?),
            "c" | "js" => {
                let file = mdir.join(rest);
                let text = std::fs::read_to_string(&file).map_err(|e| err(Some(line_no), format!("cannot read {} fragment {}: {}", dir, file.display(), e)))?;
                if dir == "c" { c.push_str(&text); c.push('\n'); } else { js.push_str(&text); js.push('\n'); }
            }
            "asset" => {
                let mut it = rest.split_whitespace();
                let (Some(aname), Some(afile)) = (it.next(), it.next()) else {
                    return Err(err(Some(line_no), "asset takes a name and a file: asset <name> <file>".to_string()));
                };
                if !valid_op_name(aname) {
                    return Err(err(Some(line_no), format!("asset name `{}` is not an identifier", aname)));
                }
                if assets.iter().any(|(n, _)| n == aname) {
                    return Err(err(Some(line_no), format!("asset `{}` is declared twice", aname)));
                }
                let file = mdir.join(afile);
                let bytes = std::fs::read(&file).map_err(|e| err(Some(line_no), format!("cannot read asset {}: {}", file.display(), e)))?;
                if bytes.contains(&0) {
                    return Err(err(Some(line_no), format!("asset {} contains a NUL byte", file.display())));
                }
                assets.push((aname.to_string(), bytes));
            }
            _ => return Err(err(Some(line_no), format!("unknown directive `{}` — expected `link`, `op`, `c`, `js`, `asset`, `c{{` or `js{{`", dir))),
        }
        n += 1;
    }
    let mut ops: Vec<ExtOp> = Vec::new();
    for spec in specs {
        let line = Some(spec.line);
        if is_core_word(&spec.name) {
            return Err(err(line, format!("extension \"{}\": op `{}` redeclares a core op — rename it (the core word always wins)", name, spec.name)));
        }
        if ops.iter().any(|o: &ExtOp| o.name == spec.name) {
            return Err(err(line, format!("extension \"{}\": op `{}` is declared twice", name, spec.name)));
        }
        let helper = spec.helper.clone().unwrap_or_else(|| format!("op_{}_{}", name, spec.name));
        let has_c = c.contains(&format!("{}(", helper));
        if !has_c {
            return Err(err(line, format!("extension \"{}\": op `{}` has no C implementation — define `static void {}(Ctx*cx)` in a c{{ }} block", name, spec.name, helper)));
        }
        let cap_idx: Vec<usize> = match spec.cap.as_deref() {
            None => Vec::new(),
            Some("fs.mmap") => vec![0, 1],
            Some(cap) => vec![CAP_NAMES.iter().position(|c| *c == cap).unwrap_or(0)],
        };
        let callback = spec.callback.as_ref().map(|(total, slots)| (*total, Vec::leak(slots.clone()) as &'static [(usize, i64)]));
        let def = Box::leak(Box::new(OpDef {
            helper: leak(helper.clone()),
            effect: spec.effect,
            caps: spec.cap.as_ref().map(|s| leak(s.clone())),
            callback,
            callback_name: spec.callback_name.as_ref().map(|s| leak(s.clone())).or_else(|| Some(leak(spec.name.clone()))),
            coercing: spec.coercing,
            callback_op: spec.callback_op,
            js: !spec.js_no && js.contains(&format!("{}(", helper)),
            usage: leak(spec.usage.clone()),
        }));
        ops.push(ExtOp { ext: name.to_string(), name: spec.name, helper, def, cap_idx, source_name: spec.source_name });
    }
    Ok(Extension { name: name.to_string(), path: path.to_path_buf(), links, assets, ops, c, js, text: text.to_string() })
}

/// Every directory the search path names for a program compiled here.
fn search_dirs() -> Vec<PathBuf> {
    let mut dirs = vec![PathBuf::from("extensions")];
    if let Ok(home) = std::env::var("HOME") {
        dirs.push(PathBuf::from(format!("{}/.nk/extensions", home)));
    }
    if let Ok(paths) = std::env::var("NKEXTPATH") {
        dirs.extend(paths.split(':').filter(|d| !d.is_empty()).map(PathBuf::from));
    }
    dirs
}

/// The extensions on the search path, by name (the first found wins).
pub fn list_installed() -> Vec<(String, PathBuf)> {
    let mut out: Vec<(String, PathBuf)> = Vec::new();
    let mut push = |name: String, path: PathBuf| {
        if valid_ext_name(&name) && path.is_file() && !out.iter().any(|(n, _)| *n == name) {
            out.push((name, path));
        }
    };
    for d in search_dirs() {
        let Ok(rd) = std::fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let p = e.path();
            if let Some(stem) = p.file_stem().and_then(|s| s.to_str()).filter(|_| p.extension().map_or(false, |x| x == "nkext")) {
                push(stem.to_string(), p.clone());
            }
            if p.is_dir() {
                if let Some(name) = p.file_name().and_then(|s| s.to_str()) {
                    let inner = p.join(format!("{}.nkext", name));
                    if inner.is_file() {
                        push(name.to_string(), inner);
                    }
                }
            }
        }
    }
    out.sort();
    out
}

/// One extension's ops, for `nk ext <name>`.
pub fn describe(ext: &Extension) -> String {
    let mut s = format!("extension \"{}\" — {}\n", ext.name, ext.path.display());
    if !ext.links.is_empty() {
        s.push_str(&format!("links: {}\n", ext.links.join(", ")));
    }
    if ext.ops.is_empty() {
        s.push_str("ops: none\n");
        return s;
    }
    s.push_str(&format!("ops (each also spelled {}.name):\n", ext.name));
    for op in &ext.ops {
        let effect = match op.def.effect {
            Some((a, b)) => format!("{} {}", a, b),
            None => "? ?".to_string(),
        };
        let cap = op.def.caps.map(|c| format!("  cap={}", c)).unwrap_or_default();
        let js = if op.def.js { "" } else { "  (C target only)" };
        let usage = if op.def.usage.is_empty() { String::new() } else { format!("  {}", op.def.usage) };
        s.push_str(&format!("  {:<18} {:<5}{}{}{}\n", op.name, effect, cap, js, usage));
    }
    s
}

/// `nk ext` / `nk ext <name>`.
pub fn command(name: Option<&str>) -> Result<String, Diagnostic> {
    let Some(name) = name else {
        let installed = list_installed();
        if installed.is_empty() {
            return Ok("no extensions found (searched ./extensions, ~/.nk/extensions, NKEXTPATH)\n".to_string());
        }
        let mut s = String::new();
        for (n, p) in &installed {
            let ops = match std::fs::read_to_string(p).ok().and_then(|t| parse_manifest(n, p, &t).ok()) {
                Some(e) if e.ops.is_empty() => "no ops".to_string(),
                Some(e) => format!("{} op(s)", e.ops.len()),
                None => "unreadable manifest".to_string(),
            };
            s.push_str(&format!("{:<16} {:<10} {}\n", n, ops, p.display()));
        }
        s.push_str("show one with: nk ext <name>\n");
        return Ok(s);
    };
    let mut exts = Extensions::default();
    exts.load(name, None)?;
    match exts.index_of(name) {
        Some(i) => Ok(describe(&exts.list[i])),
        None => Err(err(None, format!("no extension named '{}' (searched ./extensions, ~/.nk/extensions, NKEXTPATH)", name))),
    }
}

/// The runtime capability gate for an extension op, as the C call site
/// emits it: core ops gate themselves inside their implementations.
pub fn runtime_gate(helper: &str) -> String {
    let Some(def) = crate::ops::by_helper(helper) else { return String::new() };
    if !crate::ops::is_extension(helper) {
        return String::new();
    }
    let idx = |cap: &str| CAP_NAMES.iter().position(|c| *c == cap).unwrap_or(0);
    let caps: Vec<usize> = match def.caps {
        None => Vec::new(),
        Some("fs.mmap") => vec![0, 1],
        Some(cap) => vec![idx(cap)],
    };
    if caps.is_empty() {
        return String::new();
    }
    let test = caps.iter().map(|i| format!("uf_rt_cap({})", i)).collect::<Vec<_>>().join("&&");
    format!("if(!({}))uf_rt_die({},\"{}\");", test, caps[0], helper)
}

/// The JS runtime with the extensions' fragments inside its closure and
/// their ops registered in the exported table. `prelude` unchanged when no
/// extension has a JS fragment.
pub fn js_runtime(prelude: &str, exts: &Extensions) -> String {
    const FUNCS_AT: &str = "\n  return {\n    I: I, F: F, Y: Y,";
    const TABLE_END: &str = "    materialize: materialize\n  };\n})();";
    let (funcs, table) = exts.js_text();
    if funcs.is_empty() {
        return prelude.to_string();
    }
    let at = prelude.rfind(FUNCS_AT).unwrap_or_else(|| panic!("JS runtime: extension anchor (functions) not found"));
    let mut out = String::with_capacity(prelude.len() + funcs.len() + table.len() + 32);
    out.push_str(&prelude[..at]);
    out.push('\n');
    out.push_str(funcs.trim_end());
    out.push_str(&prelude[at..]);
    let end = out.rfind(TABLE_END).unwrap_or_else(|| panic!("JS runtime: extension anchor (table) not found"));
    out.insert_str(end + "    materialize: materialize".len(), &format!(",\n{}", table.trim_end().trim_end_matches(',')));
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Guard(std::path::PathBuf);
    impl Drop for Guard {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    /// A fresh `<tmp>/nk-ext-test-<pid>-<tag>` root, removed when the guard drops.
    fn temp_root(tag: &str) -> Guard {
        let dir = std::env::temp_dir().join(format!("nk-ext-test-{}-{}", std::process::id(), tag));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        Guard(dir)
    }

    /// Write `text` as `<root>/extensions/<name>/<name>.nkext`.
    fn write_manifest(root: &Path, name: &str, text: &str) -> PathBuf {
        let d = root.join("extensions").join(name);
        std::fs::create_dir_all(&d).unwrap();
        let p = d.join(format!("{}.nkext", name));
        std::fs::write(&p, text).unwrap();
        p
    }

    const GOOD: &str = "; fixture\nlink curl\nop rot13 1 1 coercing usage \"str → str\"\nop fetch 1 2 cap=ffi.use js=no\nop each 2 ? callback=2:0:1\nop map 3 1 cap=fs.mmap callback-name=map\nc{\nstatic void op_fx_rot13(Ctx*cx){}\nstatic void op_fx_fetch(Ctx*cx){}\nstatic void op_fx_each(Ctx*cx){}\nstatic void op_fx_map(Ctx*cx){}\n}\njs{\nasync function op_fx_rot13(rt){}\n}\n";

    #[test]
    fn manifest_declares_what_the_registry_needs() {
        let g = temp_root("good");
        let path = write_manifest(&g.0, "fx", GOOD);
        let e = parse_manifest("fx", &path, GOOD).unwrap();
        assert_eq!(e.links, ["curl"]);
        let names: Vec<&str> = e.ops.iter().map(|o| o.name.as_str()).collect();
        assert_eq!(names, ["rot13", "fetch", "each", "map"]);
        let op = |n: &str| e.ops.iter().find(|o| o.name == n).unwrap();
        assert_eq!((op("rot13").def.helper, op("rot13").def.effect, op("rot13").def.coercing, op("rot13").def.js), ("op_fx_rot13", Some((1, 1)), true, true));
        assert_eq!((op("rot13").def.usage, op("rot13").def.callback_name), ("str → str", Some("rot13")));
        assert_eq!((op("fetch").def.caps, op("fetch").cap_idx.as_slice(), op("fetch").def.js), (Some("ffi.use"), &[3usize][..], false));
        assert_eq!((op("each").def.effect, op("each").def.callback), (None, Some((2, &[(0usize, 1i64)][..]))));
        assert_eq!((op("map").cap_idx.as_slice(), op("map").def.callback_name), (&[0usize, 1usize][..], Some("map")));
    }

    #[test]
    fn explicit_helper_preserves_runtime_and_compiler_identity() {
        let g = temp_root("helper");
        let text = "op fresh 1 1 helper=op_fx_existing usage \"v → v\"\nc{\nstatic void op_fx_existing(Ctx*cx){}\n}\n";
        let path = write_manifest(&g.0, "fx", text);
        let e = parse_manifest("fx", &path, text).unwrap();
        assert_eq!(e.ops[0].name, "fresh");
        assert_eq!(e.ops[0].def.helper, "op_fx_existing");
        assert!(e.c.contains("op_fx_existing("));
    }

    #[test]
    fn load_finds_the_manifest_on_the_search_path_once() {
        let g = temp_root("find");
        write_manifest(&g.0, "fx", GOOD);
        assert!(Extensions::find("fx", Some(&g.0.join("src").join("main.n"))).is_some(), "walking up from the input");
        assert!(Extensions::find("nope", Some(&g.0)).is_none());
        let mut exts = Extensions::default();
        exts.load("fx", Some(&g.0)).unwrap();
        exts.load("fx", Some(&g.0)).unwrap();
        assert_eq!(exts.list.len(), 1, "a second `use` of the same extension does not reload it");
        exts.load("nope", Some(&g.0)).unwrap();
        assert_eq!(exts.list.len(), 1, "no manifest is not an error: the caller falls back to the .ufm search");
        assert_eq!(Extensions::find("fx", None), None, "nothing in ./extensions of this test's cwd");
        let bad = exts.load("bad-name", None);
        assert!(bad.err().unwrap().message.contains("is not an identifier"));
    }

    #[test]
    fn bare_names_are_first_come_and_every_op_is_namespaced() {
        let g = temp_root("first");
        let mk = |n: &str, ops: &[&str]| {
            let body: String = ops.iter().map(|o| format!("op {} 1 1\nc{{\nstatic void op_{}_{}(Ctx*cx){{}}\n}}\n", o, n, o)).collect();
            write_manifest(&g.0, n, &body);
        };
        mk("a", &["fetch", "pull"]);
        mk("b", &["fetch", "put"]);
        let mut exts = Extensions::default();
        exts.load("a", Some(&g.0)).unwrap();
        exts.load("b", Some(&g.0)).unwrap();
        let names = |v: &[&str]| v.iter().map(|s| s.to_string()).collect::<Vec<_>>();
        let ab = exts.used(&names(&["a", "b"]));
        let ba = exts.used(&names(&["b", "a"]));
        assert_eq!(exts.lookup(&ab, "fetch").unwrap().def.helper, "op_a_fetch", "the file's first extension to declare the bare name wins");
        assert_eq!(exts.lookup(&ba, "fetch").unwrap().def.helper, "op_b_fetch");
        assert_eq!(exts.lookup(&ab, "b.fetch").unwrap().def.helper, "op_b_fetch", "the namespaced path reaches the declaring extension whatever the bare winner");
        assert_eq!(exts.lookup(&ba, "a.fetch").unwrap().def.helper, "op_a_fetch");
        let only_a = exts.used(&names(&["a"]));
        assert!(exts.lookup(&only_a, "put").is_none(), "an op of an extension the file does not `use` is not a word");
        assert!(exts.lookup(&only_a, "b.put").is_none());
        assert_eq!(exts.lookup_any("put").unwrap().def.helper, "op_b_put", "…but the diagnostic can still name it");
    }

    #[test]
    fn bad_manifests_are_diagnostics() {
        let g = temp_root("bad");
        let cases: &[(&str, &str, &str)] = &[
            ("noc", "op x 1 1\n", "has no C implementation"),
            ("core", "op add 1 1\nc{\nstatic void op_core_add(Ctx*cx){}\n}\n", "redeclares a core op"),
            ("capx", "op x 1 1 cap=net\nc{\nstatic void op_capx_x(Ctx*cx){}\n}\n", "unknown capability"),
            ("flag", "op x 1 1 magic\nc{\nstatic void op_flag_x(Ctx*cx){}\n}\n", "unknown flag"),
            ("helper", "op x 1 1 helper=bad-name\nc{\nstatic void op_helper_x(Ctx*cx){}\n}\n", "helper must be a C identifier"),
            ("open", "op x 1 1\nc{\nstatic void op_open_x(Ctx*cx){}\n", "unterminated"),
            ("dup", "op x 1 1\nop x 1 2\nc{\nstatic void op_dup_x(Ctx*cx){}\n}\n", "declared twice"),
            ("dir", "op x 1 1\nblob 3\nc{\nstatic void op_dir_x(Ctx*cx){}\n}\n", "unknown directive"),
            ("asset1", "op x 1 1\nasset onearg\nc{\nstatic void op_dir_x(Ctx*cx){}\n}\n", "asset takes a name and a file"),
            ("asset2", "op x 1 1\nasset k nope.js\nc{\nstatic void op_dir_x(Ctx*cx){}\n}\n", "cannot read asset"),
        ];
        for (n, text, want) in cases {
            let path = write_manifest(&g.0, n, text);
            let d = parse_manifest(n, &path, text).err().unwrap_or_else(|| panic!("{n}: expected a diagnostic"));
            assert!(d.message.contains(want), "{n}: {} lacks {want}", d.message);
            assert_eq!(d.stage, "ext");
        }
    }

    #[test]
    fn file_fragments_and_assets_load_relative_to_the_manifest() {
        let g = temp_root("files");
        let root = &g.0;
        let dir = root.join("extensions").join("fx");
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("host.c"), "static void op_fx_tag(Ctx*cx){ (void)cx; }\n").unwrap();
        std::fs::write(dir.join("client.js"), "var s=1;\n\tif(s) s++;\n").unwrap();
        let text = "op tag 1 2 push-source-name usage \"v name v\"\nc host.c\nasset client client.js\njs{\nfunction op_fx_tag(rt){}\n}\n";
        let path = write_manifest(root, "fx", text);
        let e = parse_manifest("fx", &path, text).unwrap();
        assert!(e.c.contains("static void op_fx_tag(Ctx*cx){ (void)cx; }"), "the file fragment joins the inline one");
        assert_eq!(e.assets, [("client".to_string(), b"var s=1;\n\tif(s) s++;\n".to_vec())]);
        assert!(e.ops[0].source_name && e.ops[0].def.js);
        let mut exts = Extensions::default();
        exts.list.push(e);
        exts.install();
        assert!(takes_source_name("op_fx_tag") && !takes_source_name("op_fx_rot13"), "install publishes the flag for the parser");
        crate::ops::clear_extensions();
        let c = exts.c_text();
        assert!(c.contains("static const char uf_ext_asset_client[] = \"var s=1;\\n\\tif(s) s++;\\n\";"), "{c}");
    }

    #[test]
    fn fragments_carry_nothing_but_their_text() {
        let g = temp_root("frag");
        let path = write_manifest(&g.0, "fx", GOOD);
        let mut exts = Extensions::default();
        let mut e = parse_manifest("fx", &path, GOOD).unwrap();
        e.assets.push(("client".to_string(), b"var x=\"hi\";\n".to_vec()));
        exts.list.push(e);
        let c = exts.c_text();
        assert!(c.starts_with("/* ==== extension: fx ==== */\n") && c.contains("static void op_fx_rot13(Ctx*cx){}"));
        assert!(c.contains("static const char uf_ext_asset_client[] = \"var x=\\\"hi\\\";\\n\";"), "assets embed as C string literals: {c}");
        let (js, table) = exts.js_text();
        assert!(js.contains("async function op_fx_rot13(rt){}"));
        assert_eq!(table, "    op_fx_rot13: op_fx_rot13,\n", "only ops with a JS implementation are registered");
    }

    #[test]
    fn extension_ops_get_a_runtime_gate_and_core_ops_do_not() {
        let g = temp_root("gate");
        let path = write_manifest(&g.0, "fx", GOOD);
        let mut exts = Extensions::default();
        exts.list.push(parse_manifest("fx", &path, GOOD).unwrap());
        exts.install();
        assert_eq!(runtime_gate("op_fx_fetch"), "if(!(uf_rt_cap(3)))uf_rt_die(3,\"op_fx_fetch\");", "ffi.use is CAP_NAMES[3]");
        assert_eq!(runtime_gate("op_fx_map"), "if(!(uf_rt_cap(0)&&uf_rt_cap(1)))uf_rt_die(0,\"op_fx_map\");", "fs.mmap needs both file capabilities");
        assert_eq!(runtime_gate("op_fx_rot13"), "", "an ungated op emits nothing");
        assert_eq!(runtime_gate("op_walk"), "", "a core op gates itself");
        crate::ops::clear_extensions();
    }

    #[test]
    fn js_runtime_anchors_exist_and_injection_keeps_the_prelude_intact() {
        let prelude = crate::js_prelude::JS_PRELUDE;
        let empty = Extensions::default();
        assert_eq!(js_runtime(prelude, &empty), prelude, "no JS fragments: byte-identical runtime");
        let g = temp_root("jsrt");
        let path = write_manifest(&g.0, "fx", GOOD);
        let mut exts = Extensions::default();
        exts.list.push(parse_manifest("fx", &path, GOOD).unwrap());
        let out = js_runtime(prelude, &exts);
        assert!(out.trim_end().ends_with("    materialize: materialize,\n    op_fx_rot13: op_fx_rot13\n  };\n})();"), "{}", &out[out.len()-90..]);
        let f = out.find("/* ==== extension: fx ==== */").unwrap();
        let r = out.rfind("\n  return {\n    I: I, F: F,").unwrap();
        assert!(f < r && out[f..r].contains("async function op_fx_rot13(rt){}"), "the fragment sits inside the closure, before the export table");
        assert_eq!(out.matches("var RT = (function () {").count(), 1);
    }

    #[test]
    fn installed_ops_are_visible_through_the_registry() {
        let g = temp_root("reg");
        let path = write_manifest(&g.0, "fx", GOOD);
        let mut exts = Extensions::default();
        exts.list.push(parse_manifest("fx", &path, GOOD).unwrap());
        exts.install();
        let d = crate::ops::by_helper("op_fx_fetch").expect("the overlay serves extension rows");
        assert_eq!((d.caps, d.effect, d.js), (Some("ffi.use"), Some((1, 2)), false));
        assert!(crate::ops::is_extension("op_fx_fetch") && !crate::ops::is_extension("op_walk"), "the gate emission must tell extension ops from core ops, which gate themselves");
        crate::ops::clear_extensions();
        assert!(crate::ops::by_helper("op_fx_fetch").is_none());
    }
}
