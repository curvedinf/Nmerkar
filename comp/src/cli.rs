//! cli.rs — the `nk` / `nks` command line, parsed into a value.
//!
//! [`parse`] is a pure function of the argument list: no I/O, no exits, no
//! flags set as a side effect, so the flag grammar is unit-tested and the
//! driver only acts on the result. The package subcommands (`install`,
//! `pkg`, `tools`, `run`) are dispatched by the driver before this runs.

use crate::diag::Diagnostic;

/// What to write instead of compiling and running.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Emit {
    /// nothing: compile to a cached binary and run it
    Nothing,
    /// `--emit-c`
    C,
    /// `--emit-js`
    Js,
    /// `--emit-text` / `--to-text`
    Text,
    /// `--emit-dense` / `--to-dense`
    Dense,
}

/// Baked into the generated program.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RuntimeFlags {
    /// `--gc-threshold N` (bytes)
    pub gc_threshold: Option<u64>,
    /// `--gc-off`
    pub gc_off: bool,
    /// `--mt`
    pub force_mt: bool,
}

/// `--debug`, `--profile`, `--coverage`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct GenFlags {
    pub debug: bool,
    pub profile: bool,
    pub coverage: bool,
}

/// Capability flags; resolved against the baked policy by `sandbox::effective`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SandboxFlags {
    pub policy: Option<String>,
    /// `--sandbox FILE` (repeatable, tighten-only)
    pub sandbox_files: Vec<String>,
    /// `--workspace DIR` (repeatable)
    pub workspace_roots: Vec<String>,
    /// `--allow CAP[,CAP…]`, deduplicated in order
    pub allow_caps: Vec<String>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Cli {
    /// source files, a directory, or inline source, in order; the first is
    /// the main translation unit
    pub inputs: Vec<String>,
    /// the first input is `-e/--eval` text: never probed against the
    /// filesystem
    pub eval_first: bool,
    pub output: Option<String>,
    pub emit: Emit,
    /// `--to-text` / `--to-dense`: convert encodings instead of compiling
    pub convert: bool,
    /// `-c`: compile to the output binary, do not run
    pub compile_only: bool,
    /// everything after `--`: the compiled program's argv
    pub run_args: Vec<String>,
    pub runtime: RuntimeFlags,
    pub gen: GenFlags,
    pub sandbox: SandboxFlags,
    /// `--caps`: print the effective capabilities and exit
    pub show_caps: bool,
    /// `--device`: `cpu`, `auto`, or `vk<N>`
    pub device: Option<String>,
    /// `--dump-ir[=after=<pass>]`: print the program's instruction image
    /// after every pass (`all`) or one named pass, then exit without
    /// compiling. The front end's regression oracle.
    pub dump_ir: Option<String>,
}

impl Default for Cli {
    fn default() -> Self {
        Cli {
            inputs: Vec::new(),
            eval_first: false,
            output: None,
            emit: Emit::Nothing,
            convert: false,
            compile_only: false,
            run_args: Vec::new(),
            runtime: RuntimeFlags::default(),
            gen: GenFlags::default(),
            sandbox: SandboxFlags::default(),
            show_caps: false,
            device: None,
            dump_ir: None,
        }
    }
}

/// What the driver should do with the command line.
#[derive(Debug)]
pub enum Action {
    Compile(Cli),
    /// `-h` / `--help`: print [`USAGE`], exit 0
    Help,
    /// `-s` / `--skill`: print the agent skill template, exit 0
    Skill,
    /// `ext` / `ext <name>`: list installed extensions, or show one's ops
    Ext(Option<String>),
}

fn err(msg: String) -> Diagnostic {
    Diagnostic::user("driver", None, msg)
}

/// `cpu`, `auto`, `vk<N>`, or `vulkan<N>`.
pub fn valid_device(d: &str) -> bool {
    let numbered = |prefix: &str| {
        d.strip_prefix(prefix)
            .map_or(false, |n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit()))
    };
    d == "cpu" || d == "auto" || numbered("vk") || numbered("vulkan")
}

/// Parse `args` (without argv[0]).
pub fn parse(args: &[String]) -> Result<Action, Diagnostic> {
    // `nk ext` and `nk ext <name>` are the extension commands (`nk ./ext`
    // still compiles a file that happens to be called ext)
    if args.first().map_or(false, |a| a == "ext") {
        let rest: Vec<&String> = args[1..].iter().filter(|a| !a.starts_with('-')).collect();
        if rest.len() > 1 {
            return Err(err("usage: nk ext [name]".to_string()));
        }
        return Ok(Action::Ext(rest.first().map(|s| s.to_string())));
    }
    let mut c = Cli::default();
    let mut eval_src: Option<String> = None;
    let mut i = 0;
    while i < args.len() {
        let needs = |what: &str| err(format!("{} needs an argument", what));
        match args[i].as_str() {
            "--" => {
                // everything after `--` is the program's argv, not nk input
                c.run_args = args[i + 1..].to_vec();
                break;
            }
            "-o" => {
                i += 1;
                c.output = Some(args.get(i).cloned().ok_or_else(|| needs("-o"))?);
            }
            "-c" => c.compile_only = true,
            "--gc-threshold" => {
                i += 1;
                let raw = args
                    .get(i)
                    .cloned()
                    .ok_or_else(|| err("--gc-threshold needs a byte value (e.g. 1000000)".to_string()))?;
                c.runtime.gc_threshold = Some(
                    raw.parse::<u64>().map_err(|e| err(format!("--gc-threshold: {}", e)))?,
                );
            }
            "--gc-off" => c.runtime.gc_off = true,
            "--mt" => c.runtime.force_mt = true,
            "--profile" => c.gen.profile = true,
            "--coverage" => c.gen.coverage = true,
            "--debug" | "-D" => c.gen.debug = true,
            // handled before parsing (configure_compiler_backtrace); a `--diag` request
            // survives `--` by being read there too
            "--compiler-backtrace" | "--compiler-backtrace=full" | "--diag=json" => {}
            s if s.starts_with("--compiler-backtrace=") => {
                return Err(err("--compiler-backtrace accepts no value or `full`".to_string()));
            }
            "--emit-c" => c.emit = Emit::C,
            "--emit-js" => c.emit = Emit::Js,
            "--emit-text" => c.emit = Emit::Text,
            "--emit-dense" => c.emit = Emit::Dense,
            "--to-text" => {
                c.emit = Emit::Text;
                c.convert = true;
            }
            "--to-dense" => {
                c.emit = Emit::Dense;
                c.convert = true;
            }
            "--policy" => {
                i += 1;
                c.sandbox.policy = Some(
                    args.get(i)
                        .cloned()
                        .ok_or_else(|| err("--policy needs a name (e.g. pure, data, web, build)".to_string()))?,
                );
            }
            "--sandbox" => {
                i += 1;
                c.sandbox.sandbox_files.push(
                    args.get(i).cloned().ok_or_else(|| err("--sandbox needs a config file path".to_string()))?,
                );
            }
            "--workspace" => {
                i += 1;
                c.sandbox.workspace_roots.push(
                    args.get(i).cloned().ok_or_else(|| err("--workspace needs a directory path".to_string()))?,
                );
            }
            "--allow" => {
                i += 1;
                let list = args
                    .get(i)
                    .cloned()
                    .ok_or_else(|| err("--allow needs a capability list (e.g. proc or fs.read,proc)".to_string()))?;
                for cap in list.split(',').map(|s| s.trim()).filter(|s| !s.is_empty()) {
                    if !c.sandbox.allow_caps.iter().any(|c| c == cap) {
                        c.sandbox.allow_caps.push(cap.to_string());
                    }
                }
            }
            "-e" | "--eval" => {
                i += 1;
                eval_src = Some(args.get(i).cloned().ok_or_else(|| err("-e/--eval needs inline source".to_string()))?);
            }
            "--caps" => c.show_caps = true,
            "--device" => {
                i += 1;
                let d = args
                    .get(i)
                    .cloned()
                    .ok_or_else(|| err("--device needs a spec: cpu, auto, or vk<N> (e.g. vk0)".to_string()))?;
                if !valid_device(&d) {
                    return Err(err(format!("unknown device '{}' — use cpu, auto, or vk<N> (e.g. vk0)", d)));
                }
                c.device = Some(d);
            }
            "--dump-ir" => c.dump_ir = Some("all".to_string()),
            s if s.starts_with("--dump-ir=") => {
                let after = &s["--dump-ir=".len()..];
                let after = after.strip_prefix("after=").unwrap_or(after);
                if after != "all" && !crate::front::PASSES.contains(&after) {
                    let valid = std::iter::once("all").chain(crate::front::PASSES).collect::<Vec<_>>().join(", ");
                    return Err(err(format!("--dump-ir: unknown pass '{}' — use {}", after, valid)));
                }
                c.dump_ir = Some(after.to_string());
            }
            "-h" | "--help" => return Ok(Action::Help),
            "-s" | "--skill" => return Ok(Action::Skill),
            s if s.starts_with('-') && s.is_ascii() && s != "-" => {
                return Err(err(format!("unknown option {}", s)));
            }
            s => c.inputs.push(s.to_string()),
        }
        i += 1;
    }
    // -e/--eval inserts the explicit inline source as the FIRST input (the
    // main TU) with no file-existence probing
    if let Some(src) = eval_src {
        c.inputs.insert(0, src);
        c.eval_first = true;
    }
    Ok(Action::Compile(c))
}

/// `nk --help`, verbatim (stderr).
pub const USAGE: &str = "usage: nk [directory]                   compile+run directory (auto-discovers)\n       nk input.n... ['inline source'|-]        compile+run (cached in TMPDIR)\n       nk -e 'source' [input.n...]             compile+run explicit inline source (main TU)\n       nk -c input.n... [-o output] [--emit-c|--emit-js|--emit-text|--emit-dense]\n       nk --to-text prog.nd | --to-dense prog.n   convert encodings (writes prog.n/.nd)\n       nk -s | --skill                    print agent SKILL.md template\n       nk ext [name]                     list installed extensions, or show one's ops (SPEC.md \"Extensions\")\n       nk uruk dev FILE...               build and run a Uruk host with an empty runtime capability ceiling\n       nk uruk build FILE... [-o OUTPUT] build a pure, supervised Uruk application (cached)\n       nk uruk explain FILE... [--route ROUTE]  print the compiler's Uruk build plan\n       nk uruk test FILE...              build and run the full Uruk proposal acceptance suite\n\n  packages (SPEC.md \"Packages\"):\n       nk install [gh:owner/repo[@ref] | https://… | path:dir]   fetch + approve + pin\n              [--grant fs.read,proc]                              tool bins: grant capabilities at install\n       nk install DIR [--locked] [--refresh SRC] [--yes]         reconcile .nk/lock (libs, deps, .nk/tools)\n       nk run NAME [--policy P] args…                            run an installed tool under a ceiling\n       nk tools list | rm NAME                                    manage installed tool bins\n       nk pkg gc | keygen | pub SEED | sign SEED                  store GC; ed25519 publisher signing\n       use lib1 \"gh:owner/repo@ref\" allow fs.read                 in source: alias + grants (SPEC \"Packages\")\n\n  compiler diagnostics:\n       --compiler-backtrace[=full]  show a Rust compiler backtrace on panic\n       --diag=json                  print compile errors as one JSON line on stderr\n\n  runtime flags (baked into compiled binary):\n       --gc-threshold N   GC collection threshold in bytes (default: 1MB)\n       --gc-off            disable garbage collector entirely\n       --mt                force multi-threaded allocator (use mutex even if single-threaded)\n       --debug, -D         enable crash dump (stack trace + local/shared var dump on runtime errors)\n       --profile             per-label cost-center table on exit (calls, ns, pct of total; native target)\n       --coverage            per-label hit table on exit (uncovered labels marked; native target)\n       --                  pass remaining args to the program\n\n  sandbox flags (see SPEC.md — Sandboxing and capabilities):\n       --policy NAME       select a capability policy baked into this build (nks: pure|data|web|build)\n       --sandbox FILE      tighten capabilities with a .ufs config (repeatable, tighten-only)\n       --workspace DIR     add/intersect a filesystem workspace root (repeatable)\n       --allow CAPS        grant capabilities for this invocation, e.g. --allow proc or --allow fs.read,proc\n                           (overrides a policy deny; a --sandbox config still tightens over it)\n       --caps              print this build's effective capabilities and exit\n\n  compute flags:\n       --device SPEC       cpu | auto | vk<N> (default auto: use the Vulkan device with most free VRAM)\n                           --device cpu disables GPU offloading entirely\n";

#[cfg(test)]
mod tests {
    use super::*;

    fn compile_of(args: &[&str]) -> Cli {
        let v: Vec<String> = args.iter().map(|s| s.to_string()).collect();
        match parse(&v).expect("parses") {
            Action::Compile(c) => c,
            _ => panic!("expected a compile action"),
        }
    }

    fn error_of(args: &[&str]) -> String {
        let v: Vec<String> = args.iter().map(|s| s.to_string()).collect();
        parse(&v).expect_err("must be rejected").message
    }

    #[test]
    fn plain_program_with_run_args() {
        let c = compile_of(&["prog.n", "--", "a", "--not-a-flag"]);
        assert_eq!(c.inputs, vec!["prog.n"]);
        assert_eq!(c.run_args, vec!["a", "--not-a-flag"]);
        assert_eq!(c.emit, Emit::Nothing);
        assert!(!c.compile_only && !c.convert && !c.eval_first);
    }

    #[test]
    fn eval_is_the_first_input_and_never_probed() {
        let c = compile_of(&["-e", "1 print", "lib.n"]);
        assert_eq!(c.inputs, vec!["1 print", "lib.n"]);
        assert!(c.eval_first);
        let c = compile_of(&["lib.n", "--eval", "2 print"]);
        // --eval is always the main TU, wherever it was written
        assert_eq!(c.inputs, vec!["2 print", "lib.n"]);
    }

    #[test]
    fn flags_land_in_their_groups() {
        let c = compile_of(&[
            "-c", "-o", "bin", "--gc-threshold", "1000", "--gc-off", "--mt", "-D", "--profile",
            "--coverage", "--policy", "pure", "--sandbox", "a.ufs", "--sandbox", "b.ufs",
            "--workspace", "/w", "--allow", "proc, fs.read ,proc", "--device", "vk2", "x.n",
        ]);
        assert!(c.compile_only);
        assert_eq!(c.output.as_deref(), Some("bin"));
        assert_eq!(c.runtime, RuntimeFlags { gc_threshold: Some(1000), gc_off: true, force_mt: true });
        assert_eq!(c.gen, GenFlags { debug: true, profile: true, coverage: true });
        assert_eq!(
            c.sandbox,
            SandboxFlags {
                policy: Some("pure".to_string()),
                sandbox_files: vec!["a.ufs".to_string(), "b.ufs".to_string()],
                workspace_roots: vec!["/w".to_string()],
                allow_caps: vec!["proc".to_string(), "fs.read".to_string()],
            }
        );
        assert_eq!(c.device.as_deref(), Some("vk2"));
        assert_eq!(c.inputs, vec!["x.n"]);
    }

    #[test]
    fn emit_and_convert_flags() {
        assert_eq!(compile_of(&["--emit-c", "a.n"]).emit, Emit::C);
        assert_eq!(compile_of(&["--emit-js", "a.n"]).emit, Emit::Js);
        assert_eq!(compile_of(&["--emit-text", "a.nd"]).emit, Emit::Text);
        assert_eq!(compile_of(&["--emit-dense", "a.n"]).emit, Emit::Dense);
        let c = compile_of(&["--to-text", "a.nd"]);
        assert_eq!((c.emit, c.convert), (Emit::Text, true));
        let c = compile_of(&["--to-dense", "a.n"]);
        assert_eq!((c.emit, c.convert), (Emit::Dense, true));
    }

    #[test]
    fn help_and_skill_are_actions_not_errors() {
        let v = |a: &[&str]| a.iter().map(|s| s.to_string()).collect::<Vec<_>>();
        assert!(matches!(parse(&v(&["-h"])), Ok(Action::Help)));
        assert!(matches!(parse(&v(&["--help", "x"])), Ok(Action::Help)));
        assert!(matches!(parse(&v(&["-s"])), Ok(Action::Skill)));
        assert!(matches!(parse(&v(&["--skill"])), Ok(Action::Skill)));
        assert!(parse(&v(&[])).is_ok(), "bare `nk` is directory mode");
    }

    #[test]
    fn device_grammar() {
        for d in ["cpu", "auto", "vk0", "vk12", "vulkan1"] {
            assert!(valid_device(d), "{d}");
        }
        for d in ["", "vk", "vulkan", "vkx", "vk1a", "gpu", "vk-1", "é"] {
            assert!(!valid_device(d), "{d}");
        }
        // a multi-byte device name is rejected, not a slicing panic
        assert!(error_of(&["--device", "é"]).starts_with("unknown device"));
    }

    #[test]
    fn missing_values_and_unknown_options_carry_their_remedy() {
        for (args, want) in [
            (vec!["-o"], "-o needs an argument"),
            (vec!["--gc-threshold"], "--gc-threshold needs a byte value (e.g. 1000000)"),
            (vec!["--policy"], "--policy needs a name (e.g. pure, data, web, build)"),
            (vec!["--sandbox"], "--sandbox needs a config file path"),
            (vec!["--workspace"], "--workspace needs a directory path"),
            (vec!["--allow"], "--allow needs a capability list (e.g. proc or fs.read,proc)"),
            (vec!["-e"], "-e/--eval needs inline source"),
            (vec!["--device"], "--device needs a spec: cpu, auto, or vk<N> (e.g. vk0)"),
        ] {
            assert_eq!(error_of(&args), want, "{:?}", args);
        }
        assert!(error_of(&["--gc-threshold", "abc"]).starts_with("--gc-threshold:"));
        assert_eq!(error_of(&["--device", "gpu"]), "unknown device 'gpu' — use cpu, auto, or vk<N> (e.g. vk0)");
        assert_eq!(error_of(&["--compiler-backtrace=1"]), "--compiler-backtrace accepts no value or `full`");
        assert_eq!(error_of(&["--nope"]), "unknown option --nope");
    }

    #[test]
    fn dump_ir_grammar() {
        assert_eq!(compile_of(&["--dump-ir", "a.n"]).dump_ir.as_deref(), Some("all"));
        assert_eq!(compile_of(&["--dump-ir=all", "a.n"]).dump_ir.as_deref(), Some("all"));
        assert_eq!(compile_of(&["--dump-ir=strict", "a.n"]).dump_ir.as_deref(), Some("strict"));
        assert_eq!(compile_of(&["--dump-ir=after=sends", "a.n"]).dump_ir.as_deref(), Some("sends"));
        assert_eq!(compile_of(&["a.n"]).dump_ir, None);
        assert_eq!(
            error_of(&["--dump-ir=nope"]),
            "--dump-ir: unknown pass 'nope' — use all, merge, sends, aliases, arity, strict, uruk"
        );
    }

    // `-` (stdin) and non-ASCII words are inputs, never "unknown option"s.
    #[test]
    fn stdin_dash_and_unicode_words_are_inputs() {
        let c = compile_of(&["-", "día.n"]);
        assert_eq!(c.inputs, vec!["-", "día.n"]);
    }

    // the documented usage names the flags it documents — a flag added to the
    // parser must be added here too (the list is every flag in USAGE)
    #[test]
    fn usage_lists_every_flag() {
        for flag in [
            "-o", "-c", "--gc-threshold", "--gc-off", "--mt", "--profile", "--coverage", "--debug",
            "--emit-c", "--emit-js", "--emit-text", "--emit-dense", "--to-text", "--to-dense",
            "--policy", "--sandbox", "--workspace", "--allow", "-e", "--caps", "--device",
            "--compiler-backtrace", "--diag=json", "--skill", "--",
        ] {
            assert!(USAGE.contains(flag), "usage does not mention {flag}");
        }
    }
}
