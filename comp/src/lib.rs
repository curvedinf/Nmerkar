// nk — the Nmerkar compiler library. All logic lives in the modules below;
// the `nk` and `nks` binaries (src/main.rs, src/nks.rs) are thin wrappers.
// This crate is also built as a cdylib for wasm32-unknown-unknown, where
// wasm_api.rs exposes the JavaScript-target compiler as a library.

pub mod ast;
pub mod cache;
pub mod cc;
pub mod cli;
pub mod compute;
pub mod driver;
pub mod diag;
pub mod ed25519;
pub mod emit;
pub mod ext;
pub mod front;
pub mod gen;
pub mod gen_js;
pub mod js_prelude;
pub mod lex;
pub mod ops;
pub mod uruk;
pub mod parse;
pub mod pkg;
pub mod prelude;
pub mod sandbox;

// SPEC.md's opcode claims, enforced against the lex.rs tables (test-only).
#[cfg(test)]
mod spec_contract;

// Compile a single translation unit to JavaScript-target output: the
// self-contained ES5 script the web glue and node auto-run consume.
// Panics on unsupported constructs (the same panic the native target uses
// for codegen errors).
#[cfg(target_arch = "wasm32")]
pub mod wasm_api;

/// Compile Nmerkar source to a standalone JavaScript program. The front-end
/// passes return their diagnostics ([`try_compile_js`]); this form fails
/// with the diagnostic, as lexing, parsing and codegen do.
pub fn compile_js(src: &str) -> String {
    try_compile_js(src).unwrap_or_else(|d| crate::diag::fail(d))
}

/// [`compile_js`] with a front-end pass's user error returned as its
/// `Diagnostic` (lex and parse errors still fail with a panic).
pub fn try_compile_js(src: &str) -> Result<String, crate::diag::Diagnostic> {
    let caps = crate::sandbox::Caps::unrestricted();
    let mut structs: crate::ast::StructMap = std::collections::HashMap::new();
    let toks = crate::lex::lex_source(src);
    let parsed = crate::parse::parse(toks, &mut structs, &caps);
    if !parsed.pkg_uses.is_empty() {
        let (s, l) = &parsed.pkg_uses[0];
        crate::user_err!("parse", Some(*l), "package use \"{}\" is not supported in the wasm library build — resolve packages with `nks install` and compile via the CLI", s.source);
    }
    // the one pipeline definition (same pass order as the CLI driver)
    let parsed = crate::front::compile(
        vec![parsed],
        vec!["main".to_string()],
        &[false],
        &[],
        &mut structs,
    )?;
    Ok(crate::gen_js::gen_js(&parsed, &structs, &crate::ext::Extensions::default()))
}
