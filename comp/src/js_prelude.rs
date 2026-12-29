// js_prelude.rs — the JavaScript runtime that `--emit-js` and the wasm
// `nk_js_compile` library emit at the head of every compiled program.
//
// It is a self-contained port of the C prelude's *scalar* semantics: cells,
// type coercion, i64/f64 arithmetic (wrapped), the hand-rolled open-addressing
// map (slot-ordered, mirroring the C layout so keys/print/sortkeys match),
// iterators, containers, strings, glob, regex, JSON, fmt/print, and the op
// dispatch table. Only the op subset allowed by `gen_js` is reachable; the
// prelude implements exactly those. No JS RegExp (the C matcher is ported 1:1),
// no toFixed/toPrecision (the glibc float engine is ported by hand).
//
// The emitted file is JS_PRELUDE + one `function F_<pc>(rt, fr)` per region +
// a `__NK_API` export + (for node) an auto-run tail. The presentation layer is
// separate and never lives here.


pub const JS_PRELUDE: &str = include_str!("../runtime/js/runtime.js");
