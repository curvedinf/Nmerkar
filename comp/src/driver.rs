// driver.rs — shared CLI/compile/run driver for the `nk` and `nks` binaries.
// The only per-binary difference is the baked sandbox config passed to run().

use crate::ast::*;
use crate::compute;
use crate::emit::*;
use crate::gen::*;
use crate::lex::*;
use crate::parse::*;
use crate::sandbox::*;
use crate::user_err;
use std::collections::HashMap;
use std::env;
use std::fs;
use std::process::Command;
use std::sync::OnceLock;

// baked sandbox config (from build.rs; empty string = unrestricted build)
include!(concat!(env!("OUT_DIR"), "/baked_sb.rs"));

// A CLI-selected compiler backtrace must not leak into the generated
// program's environment. Preserve the caller's original value for restore.
static ORIGINAL_RUST_BACKTRACE: OnceLock<Option<std::ffi::OsString>> = OnceLock::new();

// ---------------- directory discovery ----------------

/// Collect all .n/.nd files in dir, sorted for deterministic compilation order.
fn collect_uf_files(dir: &std::path::Path) -> Vec<String> {
    let mut files: Vec<String> = fs::read_dir(dir)
        .unwrap_or_else(|e| user_err!("driver", None, "cannot read dir {}: {}", dir.display(), e))
        .filter_map(|e| e.ok())
        .filter_map(|e| {
            let p = e.path();
            if p.is_file() {
                if let Some(ext) = p.extension() {
                    if ext == "n" || ext == "nd" {
                        return Some(p.to_string_lossy().to_string());
                    }
                }
            }
            None
        })
        .collect();
    files.sort();
    files
}

/// Check if dir contains init.n or init.nd
fn has_init(dir: &std::path::Path) -> bool {
    dir.join("init.n").exists() || dir.join("init.nd").exists()
}

/// Recursively collect files from an init-directory: init.n first, then other
/// .n/.nd, then recurse into nested init subdirs.
fn collect_init_dir(
    dir: &std::path::Path,
    files: &mut Vec<String>,
    init_flags: &mut Vec<bool>,
) {
    // init.n (or init.nd) first — it's the thread entry point
    let init_file = if dir.join("init.n").exists() {
        dir.join("init.n").to_string_lossy().to_string()
    } else {
        dir.join("init.nd").to_string_lossy().to_string()
    };
    files.push(init_file);
    init_flags.push(true);

    // other .n/.nd in this dir (not init)
    let mut others = collect_uf_files(dir);
    others.retain(|f| {
        let p = std::path::Path::new(f);
        p.file_name().map(|n| n != "init.n" && n != "init.nd").unwrap_or(true)
    });
    for f in others {
        files.push(f);
        init_flags.push(false);
    }

    // recurse into nested init subdirs
    let subdirs: Vec<std::path::PathBuf> = fs::read_dir(dir)
        .unwrap_or_else(|e| user_err!("driver", None, "cannot read dir {}: {}", dir.display(), e))
        .filter_map(|e| e.ok())
        .filter(|e| e.path().is_dir())
        .map(|e| e.path())
        .collect();
    for sd in subdirs {
        if has_init(&sd) {
            collect_init_dir(&sd, files, init_flags);
        }
    }
}

/// Discover source files from a directory for directory mode.
/// Returns (file_paths, init_flags).
pub(crate) fn discover_directory(root: &str) -> (Vec<String>, Vec<bool>) {
    let rootpath = std::path::Path::new(root);
    let mut files: Vec<String> = Vec::new();
    let mut init_flags: Vec<bool> = Vec::new();

    // main.n (or main.nd) is the entry point — must exist
    let main_file = if rootpath.join("main.n").exists() {
        rootpath.join("main.n").to_string_lossy().to_string()
    } else if rootpath.join("main.nd").exists() {
        rootpath.join("main.nd").to_string_lossy().to_string()
    } else {
        user_err!("driver", None, "nk: no main.n found in {}", root);
    };
    files.push(main_file);
    init_flags.push(false);

    // other .n/.nd in root (not main)
    let mut others = collect_uf_files(rootpath);
    others.retain(|f| {
        let p = std::path::Path::new(f);
        p.file_name().map(|n| n != "main.n" && n != "main.nd").unwrap_or(true)
    });
    for f in others {
        files.push(f);
        init_flags.push(false);
    }

    // subdirs with init.n
    let subdirs: Vec<std::path::PathBuf> = fs::read_dir(rootpath)
        .unwrap_or_else(|e| user_err!("driver", None, "cannot read dir {}: {}", rootpath.display(), e))
        .filter_map(|e| e.ok())
        .filter(|e| e.path().is_dir())
        .map(|e| e.path())
        .collect();
    for sd in subdirs {
        if has_init(&sd) {
            collect_init_dir(&sd, &mut files, &mut init_flags);
        }
    }

    (files, init_flags)
}

// locate mods/<name>.ufm by walking up from the input's directory, then CWD,
// ~/.nk/mods, and finally each $NKMODPATH dir.
fn find_manifest(name: &str, base: Option<&std::path::Path>) -> Option<String> {
    let mut candidates: Vec<std::path::PathBuf> = Vec::new();
    if let Some(b) = base {
        let mut dir = if b.is_file() { b.parent() } else { Some(b) };
        while let Some(d) = dir {
            candidates.push(d.join(format!("mods/{}.ufm", name)));
            dir = d.parent();
        }
    }
    candidates.push(std::path::PathBuf::from(format!("mods/{}.ufm", name)));
    if let Ok(home) = env::var("HOME") {
        candidates.push(std::path::PathBuf::from(format!("{}/.nk/mods/{}.ufm", home, name)));
    }
    if let Ok(paths) = env::var("NKMODPATH") {
        for dir in paths.split(':').filter(|d| !d.is_empty()) {
            candidates.push(std::path::PathBuf::from(format!("{}/{}.ufm", dir, name)));
        }
    }
    for c in candidates {
        if let Ok(s) = fs::read_to_string(&c) {
            return Some(s);
        }
    }
    None
}

/// The agent SKILL.md template (`src/skill_template.md`) with the live
/// opcode count and list filled in.
fn skill_template() -> String {
    // Pair each live opcode with its dense glyph and usage
    let op_entries: Vec<String> = OP_NAMES
        .iter()
        .enumerate()
        .filter(|(_, n)| !n.starts_with('~'))
        .map(|(_, n)| {
            let idx = op_index(n).unwrap();
            let mn = text_mnemonic(idx);
            if mn == "~retired" {
                return None;
            }
            let glyph = char::from_u32(OP_GLYPHS[idx]).unwrap();
            let usage = op_usage(n);
            Some(if usage.is_empty() {
                format!("- {} `{}`", glyph, mn)
            } else {
                format!("- {} `{}` — {}", glyph, mn, usage)
            })
        })
        .flatten()
        .collect();
    include_str!("skill_template.md")
        .replace("{count}", &op_entries.len().to_string())
        .replace("{op_list}", &op_entries.join("\n"))
}

/// Enable Rust compiler backtraces before normal CLI parsing can panic.
/// Stop at `--`: everything after it belongs to the compiled program.
pub fn configure_compiler_backtrace(args: &[String]) {
    let mut mode = None;
    for arg in args.iter().skip(1) {
        match arg.as_str() {
            "--" => break,
            "--compiler-backtrace" => mode = Some("1"),
            "--compiler-backtrace=full" => mode = Some("full"),
            _ => {}
        }
    }
    if let Some(value) = mode {
        ORIGINAL_RUST_BACKTRACE.get_or_init(|| std::env::var_os("RUST_BACKTRACE"));
        std::env::set_var("RUST_BACKTRACE", value);
    }
}

pub fn run(args: Vec<String>, baked_sb: &str, bin_is_nks: bool) {
    // User-facing compile errors unwind as Diagnostic payloads; present them
    // here with a stable exit code instead of panic noise. Internal panics
    // keep the full default treatment (location + RUST_BACKTRACE) and exit
    // 101. The hook must not print for Diagnostics — the catch below does.
    let default_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        if info.payload().downcast_ref::<crate::diag::Diagnostic>().is_some() {
            return;
        }
        default_hook(info);
    }));
    // --diag=json must survive the `--` boundary rule: only compiler flags
    // before `--` select the diagnostic format.
    let mut diag_json = false;
    for arg in args.iter().skip(1) {
        match arg.as_str() {
            "--" => break,
            "--diag=json" => diag_json = true,
            _ => {}
        }
    }
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        run_inner(args, baked_sb, bin_is_nks)
    })) {
        Ok(()) => {}
        Err(payload) => match payload.downcast_ref::<crate::diag::Diagnostic>() {
            Some(d) if d.kind == crate::diag::DiagKind::User => {
                if diag_json {
                    eprintln!("{}", d.to_json());
                } else {
                    eprintln!("{}", d.message);
                }
                std::process::exit(1);
            }
            _ => std::process::exit(101),
        },
    }
}

/// Compile `csrc` into the cache under `key` and return the binary's path.
/// A failing C compiler keeps the generated source for inspection.
pub(crate) fn build_cached(
    cache: &crate::cache::Cache,
    key: u64,
    csrc: &str,
    links: &[String],
    debug: bool,
) -> std::path::PathBuf {
    cache
        .insert(key, |cfile, bin| {
            fs::write(cfile, csrc)
                .map_err(|e| crate::cache::InsertError::Build(format!("cannot write {}: {}", cfile.display(), e)))?;
            crate::cc::compile(cfile, bin, links, debug).map_err(|e| match e {
                crate::cc::CcError::Spawn(m) => crate::cache::InsertError::Build(format!("failed to run cc: {}", m)),
                crate::cc::CcError::Failed => crate::cache::InsertError::CompileFailed(cfile.to_path_buf()),
            })
        })
        .unwrap_or_else(|e| match e {
            crate::cache::InsertError::Build(m) => user_err!("driver", None, "{}", m),
            crate::cache::InsertError::CompileFailed(c) => {
                eprintln!("nk: cc failed; C source kept at {}", c.display());
                std::process::exit(1);
            }
        })
}

fn run_inner(args: Vec<String>, baked_sb: &str, bin_is_nks: bool) {
    // package subcommands (both binaries): fetching is driver-level, and
    // compile itself never fetches (SPEC.md "Packages")
    if args.get(1).map(|s| s.as_str()) == Some("install") {
        crate::pkg::cmd_install(&args[2..]);
        return;
    }
    if args.get(1).map(|s| s.as_str()) == Some("pkg") {
        crate::pkg::cmd_pkg(&args[2..]);
        return;
    }
    if args.get(1).map(|s| s.as_str()) == Some("tools") {
        crate::pkg::cmd_tools(&args[2..]);
        return;
    }
    if args.get(1).map(|s| s.as_str()) == Some("run") {
        crate::pkg::cmd_run(&args[2..], baked_sb);
        return;
    }
    if args.get(1).map(|s| s.as_str()) == Some("uruk") {
        crate::uruk::cmd_uruk(&args[2..]);
        return;
    }
    let cli = match crate::cli::parse(&args[1..]) {
        Ok(crate::cli::Action::Compile(c)) => c,
        Ok(crate::cli::Action::Help) => {
            eprint!("{}", crate::cli::USAGE);
            return;
        }
        Ok(crate::cli::Action::Skill) => {
            print!("{}", skill_template());
            return;
        }
        Ok(crate::cli::Action::Ext(name)) => {
            match crate::ext::command(name.as_deref()) {
                Ok(text) => print!("{}", text),
                Err(d) => crate::diag::fail(d),
            }
            return;
        }
        Err(d) => crate::diag::fail(d),
    };
    // the parsed command line, under the names the rest of this function uses
    use crate::cli::Emit;
    let crate::cli::Cli {
        mut inputs, eval_first, output, emit, convert, compile_only, run_args, runtime, gen: gen_flags, sandbox, show_caps, device,
        dump_ir,
    } = cli;
    let (emit_c, emit_js, emit_text_f, emit_dense_f) =
        (emit == Emit::C, emit == Emit::Js, emit == Emit::Text, emit == Emit::Dense);
    let (gc_threshold, gc_off, force_mt) = (runtime.gc_threshold, runtime.gc_off, runtime.force_mt);
    let (debug, profile, coverage) = (gen_flags.debug, gen_flags.profile, gen_flags.coverage);
    let crate::cli::SandboxFlags { policy, sandbox_files, workspace_roots, allow_caps } = sandbox;
    // Directory mode: bare `nk` or `nk somedir/` discovers files automatically.
    // (--caps never requires a program to be present.) `-e/--eval` source is
    // already the first input (cli.rs) and is never probed against the
    // filesystem; positional inputs behind it must be real files.
    let init_flags: Vec<bool>;
    if inputs.is_empty() && !show_caps {
        let (files, flags) = discover_directory(".");
        inputs = files;
        init_flags = flags;
    } else if inputs.len() == 1 && std::path::Path::new(&inputs[0]).is_dir() {
        let dir = inputs[0].clone();
        let (files, flags) = discover_directory(&dir);
        inputs = files;
        init_flags = flags;
    } else {
        init_flags = vec![false; inputs.len()];
    }

    // ---- effective sandbox capability set ----
    let baked_parsed: Option<(SandboxFile, String)> = if baked_sb.trim().is_empty() {
        None
    } else {
        let origin = if bin_is_nks {
            "baked into nks at build (comp/sandbox.ufs or NK_SANDBOX_CONFIG)".to_string()
        } else {
            "baked into nk at build (NK_SANDBOX_CONFIG)".to_string()
        };
        Some((parse_ufs(baked_sb, "<build-baked sandbox>"), origin))
    };
    let mut runtime_cfgs: Vec<SandboxFile> = Vec::new();
    for f in &sandbox_files {
        let src = fs::read_to_string(f)
            .unwrap_or_else(|e| user_err!("driver", None, "cannot read sandbox config {}: {}", f, e));
        let mut sf = parse_ufs(&src, f);
        if !sf.policies.is_empty() {
            user_err!("driver", None, "sandbox config {} defines [policy] sections — runtime configs may only tighten, not define policies", f);
        }
        sf.policies.clear();
        runtime_cfgs.push(sf);
    }
    // workspace/caps resolve relative roots against the main input's directory
    let base_dir: std::path::PathBuf = {
        let first = inputs
            .iter()
            .enumerate()
            .find(|(k, s)| !(eval_first && *k == 0) && s.as_str() != "-" && std::path::Path::new(s).exists())
            .map(|(_, s)| s);
        match first {
            Some(f) => std::path::Path::new(f)
                .canonicalize()
                .ok()
                .and_then(|p| p.parent().map(|d| d.to_path_buf()))
                .unwrap_or_else(|| std::env::current_dir().unwrap_or_default()),
            None => std::env::current_dir().unwrap_or_default(),
        }
    };
    let caps = effective(
        baked_parsed.as_ref().map(|(f, o)| (f, o.as_str())),
        policy.as_deref(),
        &runtime_cfgs,
        &workspace_roots,
        &allow_caps,
        &base_dir,
    );
    if show_caps {
        print!("{}", caps.report());
        print!("device: {}\n", device.as_deref().unwrap_or("auto"));
        return;
    }

    // Each input is one translation unit; the FIRST input is the main TU.
    // Non-final inputs must be files; the final input may also be inline
    // source or "-" (stdin).
    let mut structs: StructMap = HashMap::new();
    let mut tus: Vec<Program> = Vec::new();
    let mut mods: Vec<String> = Vec::new();
    let mut emit_toks: Vec<(u32, Tok)> = Vec::new();
    // schemed use sites (packages), collected across all input TUs
    let mut pkg_specs: Vec<(crate::ast::UseSpec, u32)> = Vec::new();
    // pass-A stashed units: (defmod, tokens, bare mod uses, canonical input path)
    let mut units: Vec<(String, Vec<(u32, Tok)>, Vec<String>, Option<std::path::PathBuf>)> = Vec::new();
    // the cache key must change whenever the codegen/runtime changes, so fold
    // in the compiler executable's own mtime (rebuild => new cache entries)
    let mut hash_src = String::from("codegen-rev: v13-sandbox-compute\n");
    if debug { hash_src.push_str("debug-mode\n"); }
    if profile { hash_src.push_str("profile-mode\n"); }
    if coverage { hash_src.push_str("coverage-mode\n"); }
    hash_src.push_str(&caps.describe());
    hash_src.push_str(&format!("device={}\n", device.as_deref().unwrap_or("auto")));
    if let Ok(exe) = env::current_exe() {
        if let Ok(md) = fs::metadata(&exe) {
            if let Ok(mt) = md.modified() {
                hash_src.push_str(&format!("{:?}\n", mt));
            }
        }
    }
    let emitting = emit_text_f || emit_dense_f;
    let n_in = inputs.len();
    for (k, input) in inputs.iter().enumerate() {
        let last = k == n_in - 1;
        let (src, defmod) = if eval_first && k == 0 {
            // -e/--eval source: explicit, never probed against the filesystem
            (input.clone(), "main".to_string())
        } else if input == "-" {
            let mut s = String::new();
            use std::io::Read as _;
            std::io::stdin().read_to_string(&mut s).unwrap_or_else(|e| user_err!("driver", None, "cannot read stdin: {}", e));
            (s, "main".to_string())
        } else {
            match fs::read_to_string(input) {
                Ok(s) => {
                    let stem = std::path::Path::new(input)
                        .file_stem()
                        .map(|x| x.to_string_lossy().to_string())
                        .unwrap_or_else(|| "main".to_string());
                    let clean: String = stem
                        .chars()
                        .map(|c| if c.is_ascii_alphanumeric() || c == '_' { c } else { '_' })
                        .collect();
                    (s, clean)
                }
                Err(_) if last && !input.ends_with(".nd") && !input.ends_with(".n") => {
                    (input.clone(), "main".to_string())
                }
                Err(e) => user_err!("driver", None, "cannot read {}: {}", input, e),
            }
        };
        let toks = lex_source(&src);
        hash_src.push('\u{1}');
        hash_src.push_str(&src);
        // pass A: stash the lexed unit; parsing happens after packages load
        let uses: Vec<String> = toks
            .iter()
            .filter_map(|(_, t)| match t {
                Tok::Use(s) => {
                    let (id, _) = crate::pkg::split_ref(&s.source);
                    if crate::pkg::is_schemed(&id) {
                        None
                    } else {
                        Some(s.source.clone())
                    }
                }
                _ => None,
            })
            .collect();
        for (tl, t) in toks.iter() {
            if let Tok::Use(s) = t {
                let (id, _) = crate::pkg::split_ref(&s.source);
                // dedupe on the full spec: the same source bound under two
                // aliases (or grant sets) are distinct use sites
                if crate::pkg::is_schemed(&id) && !pkg_specs.iter().any(|(u, _)| u == s) {
                    pkg_specs.push((s.clone(), *tl));
                }
            }
        }
        let is_path = input != "-"
            && (input.ends_with(".nd") || input.ends_with(".n") || std::path::Path::new(input).exists());
        let canon_base = is_path.then(|| std::path::Path::new(input).canonicalize().ok()).flatten();
        units.push((defmod, toks, uses, canon_base));
    }
    // Packages load BEFORE inputs parse: their alias-qualified structs must
    // be registered for caller-side `_cast alias:Name` resolution, and
    // their parsed TUs join the merge after the inputs (TU 0 stays main).
    let mut loaded_pkgs: Vec<crate::pkg::LoadedPkg> = Vec::new();
    if !emitting && !pkg_specs.is_empty() {
        loaded_pkgs = crate::pkg::resolve_and_load(
            &pkg_specs,
            &base_dir,
            &caps,
            baked_parsed.as_ref().map(|(f, _)| f),
            &mut structs,
        );
        for lp in &loaded_pkgs {
            hash_src.push_str(&format!(
                "pkg {} root={} grant={}\n",
                lp.pin.source,
                lp.pin.root,
                lp.grant.join(",")
            ));
        }
    }
    let mut init_flags = init_flags;
    // extensions load before the paths split: compiling needs their ops in
    // the registry, encoding conversion needs their words to stay words
    let mut exts = crate::ext::Extensions::default();
    for (_, _, uses, canon_base) in &units {
        for u in uses {
            exts.load(u, canon_base.as_deref()).unwrap_or_else(|d| crate::diag::fail(d));
        }
    }
    // every extension op is a registry row from here on: the parser reads
    // its flags, the passes and backends its stack effect and capability
    exts.install();
    if emitting {
        for (_, toks, _, _) in &units {
            emit_toks.extend(toks.iter().cloned());
        }
    } else {
        // pass B: parse each input TU (manifests prepend per-TU), then the
        // package TUs under their aliases
        for (defmod, toks, uses, canon_base) in &units {
            let base_path = canon_base.as_deref();
            let mut manifest_toks = Vec::new();
            for u in uses {
                // `use "x"` loads an extension (x.nkext), a binding manifest
                // (mods/x.ufm), or both
                let msrc = find_manifest(u, base_path).unwrap_or_else(|| {
                    if exts.index_of(u).is_some() {
                        return String::new();
                    }
                    user_err!("driver", None, "USE \"{}\": no mods/{}.ufm and no extension {}.nkext found (searched near input, CWD, ~/.nk, NKMODPATH / extensions, NKEXTPATH)", u, u, u)
                });
                hash_src.push_str(&msrc);
                let mut mt = lex_source(&msrc);
                // manifest imports are exempt from ffi.import gating: loading the
                // module was itself gated by the ffi.use module policy
                for t in mt.iter_mut() {
                    if let (ln, Tok::Import(im)) = t {
                        *t = (*ln, Tok::ManifestImport(im.clone()));
                    }
                }
                manifest_toks.append(&mut mt);
            }
            let mut toks = toks.clone();
            manifest_toks.append(&mut toks);
            let parsed = parse_with_ext(manifest_toks, &mut structs, &caps, Some(&exts), &exts.used(uses));
            tus.push(parsed);
            mods.push(defmod.clone());
        }
        for lp in loaded_pkgs.iter_mut() {
            for p in lp.tus.drain(..) {
                tus.push(p);
            }
            let n = lp.mods.len();
            mods.extend(lp.mods.drain(..));
            for _ in 0..n {
                init_flags.push(false);
            }
        }
    }
    for e in &exts.list {
        hash_src.push_str(&format!("ext {} {}\n", e.name, e.path.display()));
        hash_src.push_str(&e.text);
        // fragments and assets arrive from files next to the manifest: the
        // program changes when they do, so the key covers their contents
        hash_src.push_str(&e.c);
        hash_src.push_str(&e.js);
        for (name, bytes) in &e.assets {
            hash_src.push_str(name);
            hash_src.push('\u{1}');
            hash_src.push_str(&String::from_utf8_lossy(bytes));
        }
    }
    if emitting {
        let all_used: Vec<String> = units.iter().flat_map(|(_, _, uses, _)| uses.iter().cloned()).collect();
        let tu = exts.used(&all_used);
        let toks = resolve_implicit_loads_with(&emit_toks, &|w| exts.lookup(&tu, w).is_some());
        let s = if emit_text_f { emit_text(&toks) } else { emit_dense(&toks) };
        let derived = if convert && output.is_none() {
            if inputs.len() != 1 {
                user_err!("driver", None, "--to-text/--to-dense take exactly one input file (or use -o)");
            }
            let inp = &inputs[0];
            if inp == "-" || !std::path::Path::new(inp).exists() {
                user_err!("driver", None, "--to-text/--to-dense need a file input (or use -o with inline source)");
            }
            let stem = inp.strip_suffix(".nd").or_else(|| inp.strip_suffix(".n")).unwrap_or(inp);
            Some(format!("{}.{}", stem, if emit_text_f { "n" } else { "nd" }))
        } else {
            None
        };
        match output.as_ref().or(derived.as_ref()) {
            Some(o) => {
                fs::write(o, &s).unwrap_or_else(|e| user_err!("driver", None, "cannot write {}: {}", o, e));
                eprintln!("wrote {}", o);
            }
            None => print!("{}", s),
        }
        return;
    }
    if std::env::var("NK_DEBUG_PARSE").is_ok() {
        for (i, t) in tus.iter().enumerate() { eprintln!("[tu{}] ins={}", i, t.ins.len()); }
    }
    // one pipeline definition (front::compile): merge, send specialization,
    // alias twins, arity, strictness — in that order
    let twins: Vec<crate::front::AliasTwins> = loaded_pkgs
        .iter()
        .filter(|lp| !lp.extra_aliases.is_empty())
        .map(|lp| crate::front::AliasTwins { alias: &lp.alias, extras: &lp.extra_aliases })
        .collect();
    // `--dump-ir[=after=<pass>]`: the front end's regression oracle — print
    // the program's image after the wanted pass(es) and stop
    let mut ir_dump = String::new();
    // a pass reports a user error by returning it; failing with it here
    // presents it exactly as the boundary below always has
    let parsed = crate::front::compile_traced(tus, mods, &init_flags, &twins, &mut structs, |pass, p| {
        if dump_ir.as_deref().map_or(false, |want| want == "all" || want == pass) {
            // The uruk plan pass is a no-op for a program with no uruk op:
            // its section would only repeat `strict`'s image and churn the
            // IR snapshot corpus. A program that used uruk prints its plan.
            if pass == "uruk" && p.uruk.is_none() {
                return;
            }
            ir_dump.push_str(&format!("; == after {pass} ==\n"));
            ir_dump.push_str(&p.dump());
        }
    })
    .unwrap_or_else(|d| crate::diag::fail(d));
    if dump_ir.is_some() {
        print!("{}", ir_dump);
        return;
    }
    if std::env::var("NK_DEBUG_PARSE").is_ok() { eprintln!("[merged] ins={}", parsed.ins.len()); }
    // ---- automatic GPU offloading (no opt-in): compile the static shader
    // library (plus any fused weave-task kernels) and embed it when a Vulkan
    // toolchain is present, the device mode is not cpu, and the program has
    // eligible ops or fusable tasks. Runs BEFORE gen so the codegen can emit
    // task kernel dispatch. ----
    let device_mode = device.clone().unwrap_or_else(|| "auto".to_string());
    let mut gpu_links: Vec<String> = Vec::new();
    let mut gpu_prefix: Option<String> = None;
    let task_kernels = compute::analyze_tasks(&parsed);
    // v13.2 elementwise region fusion: works on CPU always, GPU when enabled
    let region_kernels = compute::analyze_regions(&parsed);
    let relevant = compute::program_gpu_relevant(&parsed) || !task_kernels.is_empty() || !region_kernels.is_empty();
    // the fused kernels are a value handed to codegen — task kernels only
    // when the GPU path is enabled (their fused dispatch is GPU-only)
    let mut gpu_plan = compute::GpuPlan { tasks: Vec::new(), regions: region_kernels };
    if relevant {
        let mut extras: Vec<(String, String)> = task_kernels.iter().map(|k| (k.name.clone(), k.glsl.clone())).collect();
        extras.extend(gpu_plan.regions.iter().map(|k| (k.name.clone(), k.glsl.clone())).collect::<Vec<_>>());
        if let Some((prefix, links)) = compute::gpu_enablement(&device_mode, &extras) {
            gpu_plan.tasks = task_kernels;
            gpu_links = links;
            hash_src.push_str(&prefix);
            gpu_prefix = Some(prefix);
        }
    }
    // (regions fuse on CPU regardless of GPU availability: gen guards the
    // GPU try in #ifdef NK_GPU)
    // bake runtime config into the generated binary
    let required: Vec<(String, Vec<String>)> = loaded_pkgs
        .iter()
        .map(|lp| {
            (
                lp.alias.clone(),
                lp.meta.caps.iter().filter(|(_, req)| *req).map(|(c, _)| c.clone()).collect(),
            )
        })
        .collect();
    let mut config_lines = c_bake(&caps, device.as_deref().unwrap_or("auto"), &required);
    if let Some(t) = gc_threshold {
        config_lines.push_str(&format!("  setenv(\"NK_GC_THRESHOLD\",\"{}\",1);\n", t));
    }
    if gc_off {
        config_lines.push_str("  uf_gc_on=0;\n");
    }
    if force_mt {
        config_lines.push_str("  atomic_store(&uf_gc_mt,1);\n");
    }
    let mut csrc = gen(&parsed, &structs, &GenOptions { debug, profile, coverage }, &gpu_plan, &config_lines, &exts.c_text());
    if let Some(prefix) = gpu_prefix {
        csrc = format!("{}{}", prefix, csrc);
    }

    // effective link line: pthread always (weave/chan/atom substrate), -l per USE
    let mut links: Vec<String> = vec!["-lpthread".to_string(), "-lm".to_string()];
    links.extend(gpu_links);
    for u in &parsed.uses {
        if exts.index_of(u).is_none() {
            links.push(format!("-l{}", u));
        }
    }
    for e in &exts.list {
        links.extend(e.links.iter().map(|l| format!("-l{}", l)));
    }
    if emit_c {
        let csrc = format!("// link: cc <this-file>.c {}\n{}", links.join(" "), csrc);
        match &output {
            Some(o) => {
                let path = format!("{}.c", o);
                fs::write(&path, &csrc).unwrap_or_else(|e| user_err!("driver", None, "cannot write {}: {}", path, e));
                eprintln!("wrote {}", path);
            }
            None => print!("{}", &csrc),
        }
        return;
    }
    if emit_js {
        let js = crate::gen_js::gen_js(&parsed, &structs, &exts);
        match &output {
            Some(o) => {
                let path = format!("{}.js", o);
                fs::write(&path, &js).unwrap_or_else(|e| user_err!("driver", None, "cannot write {}: {}", path, e));
                eprintln!("wrote {}", path);
            }
            None => print!("{}", &js),
        }
        return;
    }
    if compile_only {
        let out = output.unwrap_or_else(|| "a.out".to_string());
        let tmpc = format!("{}.ufc.c", out);
        fs::write(&tmpc, &csrc).unwrap_or_else(|e| user_err!("driver", None, "cannot write {}: {}", tmpc, e));
        if let Err(e) = crate::cc::compile(std::path::Path::new(&tmpc), std::path::Path::new(&out), &links, debug) {
            match e {
                crate::cc::CcError::Spawn(m) => user_err!("driver", None, "failed to run cc: {}", m),
                crate::cc::CcError::Failed => {
                    eprintln!("nk: cc failed; C source kept at {}", tmpc);
                    std::process::exit(1);
                }
            }
        }
        let _ = fs::remove_file(&tmpc);
        return;
    }
    // Default mode: compile to a cached binary (per-user, private, bounded:
    // see cache.rs) and run it.
    // Cache key = FNV-1a of all TU sources + manifests + compiler version + links.
    let mut h: u64 = 0xcbf29ce484222325;
    for b in hash_src.as_bytes().iter().chain(env!("CARGO_PKG_VERSION").as_bytes()).chain(links.join(" ").as_bytes()) {
        h ^= *b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    let cache = crate::cache::Cache::open().unwrap_or_else(|m| user_err!("driver", None, "{}", m));
    let bins = match cache.lookup(h) {
        crate::cache::Lookup::Hit(bin) => bin,
        crate::cache::Lookup::Refused(bin) => {
            // something is there that this user did not safely compile (a
            // planted link or a foreign file): drop it and rebuild — the
            // directory is ours
            let _ = fs::remove_file(&bin);
            build_cached(&cache, h, &csrc, &links, debug)
        }
        crate::cache::Lookup::Miss => build_cached(&cache, h, &csrc, &links, debug),
    };
    cache.evict_excess(h);
    let mut program = Command::new(&bins);
    program.args(&run_args);
    if let Some(original) = ORIGINAL_RUST_BACKTRACE.get() {
        match original {
            Some(value) => {
                program.env("RUST_BACKTRACE", value);
            }
            None => {
                program.env_remove("RUST_BACKTRACE");
            }
        }
    }
    let status = program.status()
        .unwrap_or_else(|e| user_err!("driver", None, "failed to run {}: {}", bins.display(), e));
    #[cfg(unix)]
    if status.code().is_none() {
        use std::os::unix::process::ExitStatusExt;
        eprintln!(
            "nk: program killed by signal {} (possible runtime crash)",
            status.signal().unwrap_or(0)
        );
    }
    std::process::exit(status.code().unwrap_or(1));
}
