//! cc.rs — invoking the system C compiler.
//!
//! The one subprocess the compile path depends on (package fetches are the
//! others). `NK_CC` names the program; the default is `cc`.

use std::path::Path;
use std::process::Command;

/// The C compiler to run: `$NK_CC`, else `cc`.
pub fn compiler() -> String {
    std::env::var("NK_CC").ok().filter(|s| !s.is_empty()).unwrap_or_else(|| "cc".to_string())
}

/// Why a compile did not produce the binary.
#[derive(Debug)]
pub enum CcError {
    /// the compiler could not be started
    Spawn(String),
    /// it ran and reported failure; the C source is still where it was written
    Failed,
}

/// The exact argv (after the program name) `cc` is invoked with.
fn args(cfile: &Path, out: &Path, links: &[String], debug: bool) -> Vec<String> {
    let mut a: Vec<String> = if debug {
        vec!["-O0".into(), "-g".into()]
    } else {
        vec!["-O3".into()]
    };
    // warnings are suppressed: generated code is not hand-written C — the
    // runtime's own warning gate is comp/tests/runtime_check.sh
    a.extend(["-w".into(), "-o".into(), out.to_string_lossy().into_owned()]);
    a.push(cfile.to_string_lossy().into_owned());
    a.extend(links.iter().cloned());
    a
}

/// Compile `cfile` (already on disk) into `out` with [`compiler`]. `debug`
/// selects `-O0 -g` over `-O3`.
pub fn compile(cfile: &Path, out: &Path, links: &[String], debug: bool) -> Result<(), CcError> {
    compile_with(&compiler(), cfile, out, links, debug)
}

/// [`compile`] with an explicit compiler program.
pub fn compile_with(cc: &str, cfile: &Path, out: &Path, links: &[String], debug: bool) -> Result<(), CcError> {
    let status = Command::new(cc)
        .args(args(cfile, out, links, debug))
        .status()
        .map_err(|e| CcError::Spawn(e.to_string()))?;
    if status.success() {
        Ok(())
    } else {
        Err(CcError::Failed)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p(x: &str) -> std::path::PathBuf {
        std::path::PathBuf::from(x)
    }

    // the argv is the contract with cc; keep it exact
    #[test]
    fn argv_shape() {
        let links = vec!["-lpthread".to_string(), "-lm".to_string()];
        assert_eq!(
            args(&p("a.c"), &p("bin"), &links, false),
            vec!["-O3", "-w", "-o", "bin", "a.c", "-lpthread", "-lm"]
        );
        assert_eq!(
            args(&p("a.c"), &p("bin"), &links, true),
            vec!["-O0", "-g", "-w", "-o", "bin", "a.c", "-lpthread", "-lm"]
        );
    }

    // A compiler that cannot be started is a `Spawn` error, never a panic.
    #[test]
    fn missing_compiler_is_a_spawn_error() {
        let r = compile_with("nk-no-such-compiler", &p("a.c"), &p("bin"), &[], false);
        assert!(matches!(r, Err(CcError::Spawn(_))), "{r:?}");
    }

    // End to end when a C compiler is on PATH; skips where there is none.
    #[test]
    fn compiles_good_c_and_reports_bad_c() {
        if Command::new(compiler()).arg("--version").output().is_err() {
            eprintln!("skipped: no C compiler on PATH");
            return;
        }
        let dir = std::env::temp_dir().join(format!("nk-cc-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let good = dir.join("good.c");
        let bad = dir.join("bad.c");
        std::fs::write(&good, "int main(void){return 0;}\n").unwrap();
        std::fs::write(&bad, "int main(void){ this is not C }\n").unwrap();
        let out = dir.join("prog");
        assert!(compile(&good, &out, &[], false).is_ok());
        assert!(out.is_file());
        assert!(matches!(compile(&bad, &out, &[], false), Err(CcError::Failed)));
        std::fs::remove_dir_all(&dir).ok();
    }
}
