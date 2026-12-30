//! `nk uruk` command family. The commands share the normal front end and
//! native backend; they do not define a second language or runtime.

use crate::ast::*;
use crate::diag::Diagnostic;
use crate::gen::GenOptions;
use crate::compute::GpuPlan;
use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

struct Compiled {
    program: Program,
    _structs: StructMap,
    _exts: crate::ext::Extensions,
    csrc: String,
    links: Vec<String>,
}

fn error(stage: &'static str, message: impl Into<String>) -> Diagnostic {
    Diagnostic::user(stage, None, message.into())
}

fn module_name(path: &str) -> String {
    Path::new(path)
        .file_stem()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_else(|| "main".to_string())
        .chars()
        .map(|c| if c.is_ascii_alphanumeric() || c == '_' { c } else { '_' })
        .collect()
}

fn uruk_runtime_cfg(caps: &crate::sandbox::Caps) -> String {
    /* The artifact is the production path, not just a compile check. Bake the
       same pure policy used by the parser, force the runtime ceiling to deny
       everything, and make the supervisor the default launch mode. The
       deployment manifest therefore describes enforcement the binary actually
       performs, rather than metadata a launcher would have to add later. */
    let mut runtime_cfg = String::from(
        "setenv(\"URUK_SUPERVISOR\",\"1\",1);\n\
         setenv(\"NK_CAP_CEILING\",\"\",1);\n",
    );
    runtime_cfg.push_str(&crate::sandbox::c_bake(caps, "cpu", &[]));
    runtime_cfg
}

fn compile_files(paths: &[String]) -> Result<Compiled, Diagnostic> {
    if paths.is_empty() {
        return Err(error("uruk", "expected at least one input .n file"));
    }
    let mut parsed_units = Vec::new();
    let mut module_names = Vec::new();
    let mut all_uses = Vec::new();
    let mut exts = crate::ext::Extensions::default();
    for path in paths {
        let src = fs::read_to_string(path).map_err(|e| error("uruk", format!("cannot read {}: {}", path, e)))?;
        let toks = crate::lex::lex_source(&src);
        let mut uses = Vec::new();
        for (_, tok) in &toks {
            if let Tok::Use(spec) = tok {
                let (id, _) = crate::pkg::split_ref(&spec.source);
                if crate::pkg::is_schemed(&id) {
                    return Err(error("uruk", "schemed package uses are not supported by this command yet"));
                }
                uses.push(spec.source.clone());
            }
        }
        let base = Path::new(path).parent().unwrap_or_else(|| Path::new("."));
        for name in &uses {
            if !all_uses.contains(name) {
                exts.load(name, Some(base)).map_err(|d| d)?;
                all_uses.push(name.clone());
            }
        }
        parsed_units.push((toks, uses));
        module_names.push(module_name(path));
    }
    exts.install();
    let mut structs = HashMap::new();
    let pure = crate::sandbox::parse_ufs(
        "name uruk-pure\ndeny fs.* proc ffi.import raw.* host.argv\nallow ffi.use\nallow-module uruk\n",
        "uruk pure policy",
    );
    let caps = crate::sandbox::effective(
        Some((&pure, "uruk pure policy")),
        None,
        &[],
        &[],
        &[],
        Path::new("."),
    );
    let mut tus = Vec::new();
    for (toks, uses) in parsed_units {
        tus.push(crate::parse::parse_with_ext(toks, &mut structs, &caps, Some(&exts), &exts.used(&uses)));
    }
    let program = crate::front::compile(tus, module_names, &vec![false; paths.len()], &[], &mut structs)?;
    let runtime_cfg = uruk_runtime_cfg(&caps);
    let csrc = crate::gen::gen(
        &program,
        &structs,
        &GenOptions::default(),
        &GpuPlan::default(),
        &runtime_cfg,
        &exts.c_text(),
    );
    let mut links = vec!["-lpthread".to_string(), "-lm".to_string()];
    for name in &program.uses {
        if exts.index_of(name).is_none() {
            links.push(format!("-l{}", name));
        }
    }
    for ext in &exts.list {
        links.extend(ext.links.iter().map(|l| format!("-l{}", l)));
    }
    Ok(Compiled { program, _structs: structs, _exts: exts, csrc, links })
}

fn plan_text(program: &Program) -> String {
    let Some(_) = program.uruk else {
        return "no Uruk plan\n".to_string();
    };
    let dump = program.dump();
    dump.find("; uruk plan\n").map(|at| dump[at..].to_string()).unwrap_or_else(|| "no Uruk plan\n".to_string())
}

/// Match a route pattern against either another pattern or a concrete path.
/// This lets `nk uruk explain FILE /notes/17` select `/notes/:id`.
fn route_matches(pattern: &str, path: &str) -> bool {
    let p: Vec<&str> = pattern.split('/').filter(|s| !s.is_empty()).collect();
    let d: Vec<&str> = path.split('/').filter(|s| !s.is_empty()).collect();
    if p.len() != d.len() {
        return false;
    }
    p.iter().zip(d.iter()).all(|(a, b)| a.starts_with(':') || a == b)
}

/// A route-scoped view of the build plan: the route, its component's
/// actions, shown values, reads/writes, template, and label contracts.
fn explain_route(program: &Program, route: &str) -> String {
    let Some(plan) = &program.uruk else {
        return "no Uruk plan\n".to_string();
    };
    let mut out = format!("; route {}\n; uruk plan\n", route);
    let matching: Vec<&UrukRoute> = plan
        .routes
        .iter()
        .filter(|r| r.pattern == route || route_matches(&r.pattern, route))
        .collect();
    if matching.is_empty() {
        out.push_str("; no matching route\n");
        return out;
    }
    let mut comps = HashSet::new();
    out.push_str("; routes\n");
    for r in &matching {
        out.push_str(&format!(
            "  {} -> {} {} public={} captures=[{}] L{} F{}\n",
            r.pattern,
            r.handler.as_deref().unwrap_or("?"),
            if r.api { "api" } else { "page" },
            r.public as u8,
            r.segments.iter().filter(|s| s.starts_with(':')).map(|s| &s[1..]).collect::<Vec<_>>().join(","),
            r.line,
            r.file
        ));
        if let Some(handler) = &r.handler {
            if let Some(&pc) = program.labels.get(handler) {
                comps.insert(pc);
            }
        }
    }
    let route_actions: Vec<&UrukAction> = plan
        .actions
        .iter()
        .filter(|a| comps.contains(&a.comp))
        .collect();
    for a in &route_actions {
        comps.insert(a.comp);
        if let Some(&pc) = program.labels.get(&a.label) {
            comps.insert(pc);
        }
    }
    let action_labels: HashSet<String> = route_actions.iter().map(|a| a.label.clone()).collect();
    let in_component = |pc: usize| comps.contains(&pc) || action_labels.contains(&program.name_opt(pc).unwrap_or_default());
    out.push_str("; models\n");
    let mut model_names = HashSet::new();
    for site in plan.reads.iter().chain(plan.writes.iter()).filter(|s| in_component(s.comp)) {
        if let Some((model, _)) = site.op.split_once('.') {
            model_names.insert(model.to_string());
        }
    }
    for m in plan.models.iter().filter(|m| model_names.contains(&m.name)) {
        out.push_str(&format!(
            "  {} {{{}}} L{} F{}\n",
            m.name,
            m.fields.iter().map(|(f, t)| format!("{}:{}", f, t)).collect::<Vec<_>>().join(", "),
            m.line,
            m.file
        ));
    }
    out.push_str("; actions\n");
    for a in plan.actions.iter().filter(|a| in_component(a.comp)) {
        out.push_str(&format!(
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
    out.push_str("; shows\n");
    for s in plan.shows.iter().filter(|s| in_component(s.comp)) {
        out.push_str(&format!("  {} comp={} L{} F{}\n", s.name, s.comp, s.line, s.file));
    }
    out.push_str("; templates\n");
    for t in plan.templates.iter().filter(|t| in_component(t.comp)) {
        out.push_str(&format!("  string={} comp={} L{} F{}\n", t.string, t.comp, t.line, t.file));
        for e in &t.events {
            out.push_str(&format!(
                "  event {} -> {} args=[{}]\n",
                e.event,
                e.action,
                e.args.iter().map(|a| format!("{:?}", a)).collect::<Vec<_>>().join(", ")
            ));
        }
    }
    out.push_str("; reads\n");
    for s in plan.reads.iter().filter(|s| in_component(s.comp)) {
        out.push_str(&format!("  {} comp={} L{} F{}\n", s.op, s.comp, s.line, s.file));
    }
    out.push_str("; writes\n");
    for s in plan.writes.iter().filter(|s| in_component(s.comp)) {
        out.push_str(&format!("  {} comp={} L{} F{}\n", s.op, s.comp, s.line, s.file));
    }
    out.push_str("; uruk labels (bare pc arity label)\n");
    for l in plan.labels.iter().filter(|l| in_component(l.pc)) {
        out.push_str(&format!("  {} {} {} {}\n", l.name, l.pc, l.arity, l.label));
    }
    out.push_str("; uruk contracts\n");
    for c in plan.contracts.iter().filter(|c| {
        program.labels.get(&c.label).map_or(false, |&pc| in_component(pc))
    }) {
        out.push_str(&format!(
            "  {} params=[{}] result={} required={} range=[{},{}]\n",
            c.label,
            c.params.iter().map(|p| p.as_deref().unwrap_or("?")).collect::<Vec<_>>().join(","),
            c.result.as_deref().unwrap_or("?"),
            c.required.as_deref().unwrap_or("?"),
            c.min.map(|v| v.to_string()).unwrap_or_else(|| "?".into()),
            c.max.map(|v| v.to_string()).unwrap_or_else(|| "?".into())
        ));
    }
    out
}

fn fnv1a(bytes: &[u8]) -> u64 {
    let mut h = 0xcbf29ce484222325u64;
    for b in bytes {
        h ^= *b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    h
}

fn build(program: &Compiled) -> Result<PathBuf, Diagnostic> {
    let key = fnv1a(format!("{}\u{1}{}\u{1}{}", env!("CARGO_PKG_VERSION"), program.csrc, program.links.join(" ")).as_bytes());
    let cache = crate::cache::Cache::open().map_err(|m| error("uruk", m))?;
    let bins = match cache.lookup(key) {
        crate::cache::Lookup::Hit(bin) => bin,
        crate::cache::Lookup::Refused(bin) => {
            let _ = fs::remove_file(&bin);
            crate::driver::build_cached(&cache, key, &program.csrc, &program.links, false)
        }
        crate::cache::Lookup::Miss => crate::driver::build_cached(&cache, key, &program.csrc, &program.links, false),
    };
    cache.evict_excess(key);
    Ok(bins)
}

fn input_and_output(args: &[String]) -> Result<(Vec<String>, Option<String>), Diagnostic> {
    let mut inputs = Vec::new();
    let mut output = None;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "-o" => {
                i += 1;
                output = Some(args.get(i).ok_or_else(|| error("uruk", "-o needs a path"))?.clone());
            }
            "--device" => {
                i += 1;
                let _ = args.get(i).ok_or_else(|| error("uruk", "--device needs a value"))?;
            }
            flag if flag.starts_with('-') => return Err(error("uruk", format!("unknown option `{}`", flag))),
            value => inputs.push(value.to_string()),
        }
        i += 1;
    }
    if inputs.is_empty() {
        return Err(error("uruk", "expected at least one input .n file"));
    }
    Ok((inputs, output))
}

fn cmd_explain(args: &[String]) -> Result<(), Diagnostic> {
    let mut inputs = Vec::new();
    let mut route = None;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--route" => {
                i += 1;
                route = Some(args.get(i).ok_or_else(|| error("uruk", "--route needs a value"))?.clone());
            }
            flag if flag.starts_with('-') => return Err(error("uruk", format!("unknown option `{}`", flag))),
            value => inputs.push(value.to_string()),
        }
        i += 1;
    }
    // Preserve the original `explain FILE [ROUTE]` spelling while allowing
    // multiple input files.  An absolute route is distinguishable from an
    // existing input file.
    if route.is_none() && inputs.len() > 1 {
        let last = inputs.last().cloned().unwrap();
        if last.starts_with('/') && !Path::new(&last).is_file() {
            route = Some(inputs.pop().unwrap());
        }
    }
    if inputs.is_empty() {
        return Err(error("uruk", "usage: nk uruk explain FILE... [--route ROUTE]"));
    }
    let compiled = compile_files(&inputs)?;
    if let Some(route) = route {
        print!("{}", explain_route(&compiled.program, &route));
    } else {
        print!("{}", plan_text(&compiled.program));
    }
    Ok(())
}

fn write_client_module(compiled: &Compiled, input: &str, output: Option<&str>) -> Result<PathBuf, Diagnostic> {
    let path = output
        .map(|out| format!("{}.client.js", out))
        .unwrap_or_else(|| format!("{}.client.js", input));
    let module = crate::gen_js::gen_js_client_module(&compiled.program, &compiled._structs, &compiled._exts);
    fs::write(&path, module).map_err(|e| error("uruk", format!("cannot write {}: {}", path, e)))?;
    Ok(PathBuf::from(path))
}

fn json_string(text: &str) -> String {
    format!("\"{}\"", text.replace('\\', "\\\\").replace('"', "\\\""))
}

fn write_deployment_manifest(compiled: &Compiled, input: &str, output: Option<&str>) -> Result<PathBuf, Diagnostic> {
    let path = output
        .map(|out| format!("{}.uruk.json", out))
        .unwrap_or_else(|| format!("{}.uruk.json", input));
    let mut json = String::from("{\"contract\":1,\"supervisor\":true,\"policy\":\"uruk-pure\",\"capabilities\":{\"deny\":[\"fs.*\",\"proc\",\"ffi.import\",\"raw.*\",\"host.argv\"],\"allow\":[\"ffi.use\"],\"modules\":[\"uruk\"]},\"models\":[");
    if let Some(plan) = &compiled.program.uruk {
        for (index, model) in plan.models.iter().enumerate() {
            if index > 0 { json.push(','); }
            json.push_str(&format!("{{\"name\":{},\"fields\":[", json_string(&model.name)));
            for (field_index, (name, ty)) in model.fields.iter().enumerate() {
                if field_index > 0 { json.push(','); }
                json.push_str(&format!("{{\"name\":{},\"type\":{}}}", json_string(name), json_string(ty)));
            }
            json.push_str("]}");
        }
        json.push_str("],\"routes\":[");
        for (index, route) in plan.routes.iter().enumerate() {
            if index > 0 { json.push(','); }
            json.push_str(&format!(
                "{{\"pattern\":{},\"handler\":{},\"public\":{},\"api\":{}}}",
                json_string(&route.pattern),
                route.handler.as_deref().map(json_string).unwrap_or_else(|| "null".to_string()),
                route.public,
                route.api
            ));
        }
        json.push_str("],\"actions\":[");
        for (index, action) in plan.actions.iter().enumerate() {
            if index > 0 { json.push(','); }
            json.push_str(&format!("{{\"name\":{},\"arity\":{},\"params\":[", json_string(&action.name), action.arity));
            for (param_index, name) in action.params.iter().enumerate() {
                if param_index > 0 { json.push(','); }
                let ty = action.param_types.get(param_index).cloned().flatten();
                json.push_str(&format!("{{\"name\":{},\"type\":{}}}", json_string(name), ty.as_deref().map(json_string).unwrap_or_else(|| "null".to_string())));
            }
            json.push_str("],\"jobs\":[");
            for (job_index, label) in action.jobs.iter().enumerate() {
                if job_index > 0 { json.push(','); }
                json.push_str(&json_string(label));
            }
            json.push_str("]}");
        }
    }
    json.push_str("]}");
    fs::write(&path, json).map_err(|e| error("uruk", format!("cannot write {}: {}", path, e)))?;
    Ok(PathBuf::from(path))
}

fn cmd_build(args: &[String]) -> Result<(), Diagnostic> {
    let (inputs, output) = input_and_output(args)?;
    let compiled = compile_files(&inputs)?;
    let bins = build(&compiled)?;
    let client_output = write_client_module(&compiled, &inputs[0], output.as_deref())?;
    let manifest_output = write_deployment_manifest(&compiled, &inputs[0], output.as_deref())?;
    if let Some(out) = output {
        fs::copy(&bins, &out).map_err(|e| error("uruk", format!("cannot copy {} to {}: {}", bins.display(), out, e)))?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&out, fs::Permissions::from_mode(0o700))
                .map_err(|e| error("uruk", format!("cannot make {} executable: {}", out, e)))?;
        }
        println!("{}", out);
    } else {
        println!("{}", bins.display());
    }
    println!("{}", client_output.display());
    println!("{}", manifest_output.display());
    Ok(())
}

fn cmd_dev(args: &[String]) -> Result<(), Diagnostic> {
    let (inputs, output) = input_and_output(args)?;
    let compiled = compile_files(&inputs)?;
    let mut bins = build(&compiled)?;
    let client_output = write_client_module(&compiled, &inputs[0], output.as_deref())?;
    let _manifest_output = write_deployment_manifest(&compiled, &inputs[0], output.as_deref())?;
    if let Some(out) = output {
        fs::copy(&bins, &out).map_err(|e| error("uruk", e.to_string()))?;
        bins = PathBuf::from(out);
    }
    let status = Command::new(&bins)
        .env("NK_CAP_CEILING", "")
        .env("URUK_SUPERVISOR", "1")
        .env("URUK_CLIENT_MODULE", &client_output)
        .status()
        .map_err(|e| error("uruk", format!("cannot run {}: {}", bins.display(), e)))?;
    std::process::exit(status.code().unwrap_or(1));
}

fn cmd_test(args: &[String]) -> Result<(), Diagnostic> {
    let (inputs, _) = input_and_output(args)?;
    let compiled = compile_files(&inputs)?;
    let bins = build(&compiled)?;
    let listener = std::net::TcpListener::bind("127.0.0.1:0")
        .map_err(|e| error("uruk", format!("cannot allocate a test port: {}", e)))?;
    let port = listener.local_addr().map_err(|e| error("uruk", e.to_string()))?.port();
    drop(listener);
    let root = Path::new("/tmp/opencode").join(format!("nk-uruk-test-{}", std::process::id()));
    fs::create_dir_all(&root).map_err(|e| error("uruk", e.to_string()))?;
    let db = root.join("ledger.db");
    let mut child = Command::new(&bins)
        .env("URUK_PORT", port.to_string())
        .env("URUK_DB", &db)
        .env("URUK_POOLS", "default:1")
        .env("NK_CAP_CEILING", "")
        .env("URUK_SUPERVISOR", "1")
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .map_err(|e| error("uruk", format!("cannot start test host: {}", e)))?;
    let mut ok = false;
    for _ in 0..100 {
        if let Ok(mut stream) = std::net::TcpStream::connect(("127.0.0.1", port)) {
            use std::io::{Read, Write};
            let _ = stream.write_all(b"GET /_uruk/me HTTP/1.0\r\nHost: localhost\r\n\r\n");
            let mut response = String::new();
            let _ = stream.read_to_string(&mut response);
            if response.starts_with("HTTP/1.1 200") || response.starts_with("HTTP/1.0 200") {
                ok = true;
                break;
            }
        }
        std::thread::sleep(std::time::Duration::from_millis(50));
    }
    let _ = child.kill();
    let _ = child.wait();
    let _ = fs::remove_dir_all(&root);
    if !ok {
        return Err(error("uruk", "the test host did not answer /_uruk/me with 200"));
    }
    println!("uruk test: smoke pass");
    if std::env::var_os("NK_URUK_TEST_SMOKE").is_some() {
        return Ok(());
    }
    let mut script = PathBuf::from("extensions/uruk/tests/acceptance.sh");
    if !script.exists() {
        script = Path::new(env!("CARGO_MANIFEST_DIR")).join("../extensions/uruk/tests/acceptance.sh");
    }
    if !script.exists() {
        return Err(error("uruk", "the Uruk acceptance runner is not installed at extensions/uruk/tests/acceptance.sh"));
    }
    let compiler = std::env::current_exe().map_err(|e| error("uruk", format!("cannot locate the compiler: {}", e)))?;
    let tmp = if Path::new("/tmp/opencode").is_dir() { "/tmp/opencode" } else { "/tmp" };
    let status = Command::new("sh")
        .arg(&script)
        .arg(&compiler)
        .env("TMPDIR", tmp)
        .status()
        .map_err(|e| error("uruk", format!("cannot run the acceptance runner: {}", e)))?;
    if !status.success() {
        return Err(error("uruk", "one or more Uruk acceptance gates failed"));
    }
    println!("uruk test: acceptance pass");
    Ok(())
}

pub fn cmd_uruk(args: &[String]) {
    let result = match args.first().map(String::as_str) {
        Some("explain") => cmd_explain(&args[1..]),
        Some("build") => cmd_build(&args[1..]),
        Some("dev") => cmd_dev(&args[1..]),
        Some("test") => cmd_test(&args[1..]),
        _ => Err(error("uruk", "usage: nk uruk dev|build|explain|test ...")),
    };
    if let Err(d) = result {
        crate::diag::fail(d);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn runtime_config_bakes_pure_policy_supervisor_and_empty_ceiling() {
        let pure = crate::sandbox::parse_ufs(
            "name uruk-pure\ndeny fs.* proc ffi.import raw.* host.argv\nallow ffi.use\nallow-module uruk\n",
            "uruk pure policy",
        );
        let caps = crate::sandbox::effective(
            Some((&pure, "uruk pure policy")),
            None,
            &[],
            &[],
            &[],
            Path::new("."),
        );
        let cfg = uruk_runtime_cfg(&caps);
        assert!(cfg.contains("setenv(\"URUK_SUPERVISOR\",\"1\",1);"), "{cfg}");
        assert!(cfg.contains("setenv(\"NK_CAP_CEILING\",\"\",1);"), "{cfg}");
        assert!(cfg.contains("uf_sb_on=1;"), "{cfg}");
        assert!(cfg.contains("uf_rt_ceiling();"), "{cfg}");
    }
}
