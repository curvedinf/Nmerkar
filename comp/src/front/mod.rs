//! The compile pipeline, defined once.
//!
//! One file per whole-program pass: [`merge`], [`sends`], [`aliases`],
//! [`arity`], [`strict`] (the scope pass, [`scope`], runs inside `merge`),
//! and [`uruk`] — the Uruk build plan, which records what the compiler
//! knows about a program that `use "uruk"` and rejects its structural
//! registration errors. Each is a
//! `run(&mut Program, &Ctx) -> Result<(), Diagnostic>`: a pass
//! reports a user error by returning it — nothing here panics for one — and
//! [`PIPELINE`] is the table [`compile_traced`] walks. `parse.rs` lowers
//! tokens to instructions.
//!
//! Every entry point — the CLI driver, the wasm library's `compile_js`, and
//! the codegen tests — lowers translation units through [`compile`], so the
//! pass order is one contract instead of one per call site. The order is
//! load-bearing: send specialization runs before the arity checker (it
//! elides the selector+send pair's transient stack effect), and the
//! strictness pass runs on the specialized, arity-checked program. The
//! uruk pass runs last: the plan it records describes the final program.

pub mod aliases;
pub mod arity;
pub mod merge;
pub mod scope;
pub mod sends;
pub mod strict;
mod uruk_types;
pub mod uruk;

use crate::ast::{Program, StructMap};
use crate::diag::Diagnostic;
use std::cell::{RefCell, RefMut};

/// A use alias whose package content is already compiled under another
/// alias: every mangled label and qualified struct is twinned under
/// `alias` (SPEC "Packages", use aliases).
pub struct AliasTwins<'a> {
    pub alias: &'a str,
    pub extras: &'a [String],
}

/// What the passes read besides the program. The translation units are
/// taken by `merge`; the struct table belongs to the caller and the
/// `aliases` pass extends it, so it sits behind a `RefCell`.
pub struct Ctx<'a> {
    tus: RefCell<Vec<Program>>,
    mods: Vec<String>,
    init_flags: Vec<bool>,
    twins: &'a [AliasTwins<'a>],
    structs: RefCell<&'a mut StructMap>,
}

impl<'a> Ctx<'a> {
    pub fn new(
        tus: Vec<Program>,
        mods: Vec<String>,
        init_flags: &[bool],
        twins: &'a [AliasTwins<'a>],
        structs: &'a mut StructMap,
    ) -> Self {
        Ctx {
            tus: RefCell::new(tus),
            mods,
            init_flags: init_flags.to_vec(),
            twins,
            structs: RefCell::new(structs),
        }
    }

    /// The translation units, in merge order — `merge` takes them once.
    pub fn take_tus(&self) -> Vec<Program> {
        std::mem::take(&mut self.tus.borrow_mut())
    }

    /// Each translation unit's module name, in merge order.
    pub fn mods(&self) -> &[String] {
        &self.mods
    }

    /// Whether each translation unit is an init unit (its entry pc goes in
    /// `init_pcs`), in merge order.
    pub fn init_flags(&self) -> &[bool] {
        &self.init_flags
    }

    /// The alias twins to add.
    pub fn twins(&self) -> &[AliasTwins<'a>] {
        self.twins
    }

    /// The struct table, for the pass that extends it.
    pub fn structs_mut(&self) -> RefMut<'_, StructMap> {
        RefMut::map(self.structs.borrow_mut(), |s| &mut **s)
    }
}

/// One whole-program pass: its name in the trace and its `run`.
pub struct Pass {
    pub name: &'static str,
    pub run: fn(&mut Program, &Ctx) -> Result<(), Diagnostic>,
}

/// The pass names, in pipeline order — the `after` values `nk --dump-ir`
/// accepts.
pub const PASSES: [&str; 6] = ["merge", "sends", "aliases", "arity", "strict", "uruk"];

/// The passes, in pipeline order, named from [`PASSES`].
pub const PIPELINE: [Pass; 6] = [
    Pass { name: PASSES[0], run: merge::run },
    Pass { name: PASSES[1], run: sends::run },
    Pass { name: PASSES[2], run: aliases::run },
    Pass { name: PASSES[3], run: arity::run },
    Pass { name: PASSES[4], run: strict::run },
    Pass { name: PASSES[5], run: uruk::run },
];

/// Merge translation units into one program and run every whole-program
/// pass, in the order the backends assume. A user error in a pass comes
/// back as its `Diagnostic`.
pub fn compile(
    tus: Vec<Program>,
    mods: Vec<String>,
    init_flags: &[bool],
    twins: &[AliasTwins],
    structs: &mut StructMap,
) -> Result<Program, Diagnostic> {
    compile_traced(tus, mods, init_flags, twins, structs, |_, _| {})
}

/// [`compile`] with a hook that sees the program after every pass that
/// succeeded, named from [`PASSES`] — the one place `nk --dump-ir` and the
/// IR snapshot (`comp/tests/emit_snapshot.sh --ir`) observe the front end.
pub fn compile_traced(
    tus: Vec<Program>,
    mods: Vec<String>,
    init_flags: &[bool],
    twins: &[AliasTwins],
    structs: &mut StructMap,
    mut after: impl FnMut(&str, &Program),
) -> Result<Program, Diagnostic> {
    let cx = Ctx::new(tus, mods, init_flags, twins, structs);
    let mut p = Program::empty();
    for pass in &PIPELINE {
        (pass.run)(&mut p, &cx)?;
        after(pass.name, &p);
    }
    Ok(p)
}

/// The single-TU form every test uses: one main unit, no packages. Fails
/// with the diagnostic (`diag::fail`), as the driver does; a test that
/// asserts on an error calls the pass and matches on its `Result`.
pub fn compile_one(tu: Program, structs: &mut StructMap) -> Program {
    compile(vec![tu], vec!["main".to_string()], &[false], &[], structs)
        .unwrap_or_else(|d| crate::diag::fail(d))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ast::Ins;
    use crate::lex::lex_source;
    use crate::parse::parse;
    use crate::sandbox::Caps;

    fn compile_src(src: &str) -> Program {
        let mut structs = StructMap::new();
        let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
        compile_one(tu, &mut structs)
    }

    // One record per label (`Program::label_meta`), keyed by the label's pc
    // in the final program — so the backends look a frame up under the id
    // they compute, never a pre-compaction pc.
    #[test]
    fn label_meta_is_one_record_per_label() {
        // `cnt++` folds to an atomic op and drops Nops ahead of the labels
        let p = compile_src("0 cnt!\ncnt++\n3 bump for\n5 'wrap print\nret\nbump: k! k print ret\nwrap: n!\n  0 b!\n  n 1 add b!\n  b\n  ret\n");
        let wrap = p.labels["main:wrap"];
        let bump = p.labels["main:bump"];
        assert_eq!(p.name_opt(wrap).as_deref(), Some("wrap"));
        assert_eq!(p.name_opt(bump).as_deref(), Some("bump"));
        assert!(p.line_opt(wrap).unwrap() > 0);
        // a call entry owns its frame, keyed by its own pc; a continuation
        // (a `for` body) shares the caller's frame and owns none
        assert_eq!((p.frame_size(wrap), p.ins[wrap].body), (2, wrap));
        assert_eq!((p.frame_opt(bump), p.ins[bump].body), (None, 0));
        for (pc, _) in p.frames() {
            assert!(pc == 0 || p.labels.values().any(|&l| l == pc), "frame key {} is not a label pc", pc);
        }
        // params only when declared; slot names ride with the frame
        assert_eq!((p.param_count(wrap), p.param_count(bump)), (1, 1));
        assert!(p.params_of(0).is_none());
        assert_eq!(p.label(wrap).unwrap().local_names, vec!["n".to_string(), "b".to_string()]);
        assert!(p.label(bump).unwrap().local_names.is_empty());
        assert_eq!(p.local_names_of(0), Some(&["k".to_string()][..]));
        assert!(p.has_frames());
        // the dump image keeps its six sections in order, entries under the
        // label pcs
        let d = p.dump();
        let mut at = 0;
        for sec in ["; local_counts\n", "; label_params\n", "; param_pcs\n", "; label_lines\n", "; label_names\n", "; local_names\n"] {
            at += d[at..].find(sec).unwrap_or_else(|| panic!("section {:?} missing or out of order", sec)) + sec.len();
        }
        assert!(d.contains(&format!("\n; local_counts\n  0 1\n  {} 2\n", wrap)), "{}", d);
    }

    // A dotted built-in send with no user override must not survive the
    // pipeline as a dispatch: it specializes to the direct helper.
    #[test]
    fn builtin_send_specializes_to_the_direct_helper() {
        let p = compile_src("[1 2 3] l!\n'l.length print\nret\n");
        assert!(
            !p.ops().any(|i| matches!(i, Ins::Send)),
            "a built-in send survived the pipeline: {:?}",
            p.ins
        );
        assert!(p.ops().any(|i| matches!(i, Ins::Simple("op_len"))));
    }

    // A user @Type override owns its selector: that send stays a dispatch.
    #[test]
    fn user_method_keeps_its_dispatch() {
        let p = compile_src("@list\nmylen: self!\n  ret 99\n[1 2 3] l!\n'l.mylen print\nret\n");
        assert!(
            p.ops().any(|i| matches!(i, Ins::Send)),
            "the user override lost its dispatch: {:?}",
            p.ins
        );
    }

    // Every pass is observed, in order, and the dump is a stable image of it.
    #[test]
    fn trace_sees_every_pass_and_the_dump_is_stable() {
        let mut seen = Vec::new();
        let mut dumps = Vec::new();
        // a dotted built-in send (specialized in `sends`) inside a for-body callback
        let src = "[1 2 3] l!\n3 step for\nret\nstep: i!\n  i 'l.length add print\n  ret\n";
        let run = |seen: &mut Vec<String>, dumps: &mut Vec<String>| {
            let mut structs = StructMap::new();
            let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
            compile_traced(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs, |pass, p| {
                seen.push(pass.to_string());
                dumps.push(p.dump());
            })
            .expect("the pipeline accepts this program")
        };
        run(&mut seen, &mut dumps);
        assert_eq!(seen, PASSES.to_vec());
        let mut seen2 = Vec::new();
        let mut dumps2 = Vec::new();
        run(&mut seen2, &mut dumps2);
        assert_eq!(dumps, dumps2, "the dump must not depend on hash order");
        let last = dumps.last().unwrap();
        // labels are mangled with the TU name; lines and files travel with each instruction
        assert!(last.contains("; labels (pc name)\n10 main:step\n") && last.contains("\n    1 L1    F0 PushI(1)\n"), "{last}");
        // send specialization happened between the first two passes
        assert!(dumps[0].contains("Send"), "the merged program still dispatches");
        assert!(!dumps[1].contains("Send"), "after `sends` the built-in send is a direct call");
    }

    fn tu_of(src: &str, structs: &mut StructMap) -> Program {
        parse(lex_source(src), structs, &Caps::unrestricted())
    }

    // A pass reports a user error by returning it: the diagnostic is a
    // value, with no panic and no hook.
    #[test]
    fn a_pass_error_is_returned_as_a_diagnostic() {
        let mut structs = StructMap::new();
        let tu = tu_of("entry:\n  3 'add2\n  ret\nadd2: a! b!\n  ret a b add\n", &mut structs);
        let d = compile(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs)
            .err().expect("the call leaves one value for two parameters");
        assert_eq!(d.stage, "parse");
        assert_eq!(d.line, Some(2));
        assert!(d.message.starts_with("label 'main:add2' declares 2 parameter(s) (a b)"), "{}", d.message);
    }

    // ...including the scope errors, which the merge pass raises
    #[test]
    fn a_scope_error_is_returned_from_the_merge_pass() {
        let mut structs = StructMap::new();
        let tu = tu_of("entry:\n  x print\n  ret\n", &mut structs);
        let d = compile(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs)
            .err().expect("a never-assigned read is rejected");
        assert!(d.message.contains("x' is read but never assigned anywhere"), "{}", d.message);
    }

    // the trace shows a pass only when it succeeded: it stops at the
    // failing one
    #[test]
    fn the_trace_stops_at_the_failing_pass() {
        let mut structs = StructMap::new();
        let tu = tu_of("entry:\n  3 strict 4 add print\n  ret\n", &mut structs);
        let mut seen = Vec::new();
        let r = compile_traced(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs, |pass, _| seen.push(pass.to_string()));
        assert!(r.is_err(), "an implicit coercion of a strict value is rejected");
        assert_eq!(seen, PASSES[..4].to_vec());
        assert!(r.err().unwrap().message.starts_with("strict: a strict value cannot be implicitly coerced by `add`"));
    }

    // the pass table and the accepted `--dump-ir` names are one list
    #[test]
    fn the_pipeline_is_named_from_passes() {
        assert_eq!(PIPELINE.iter().map(|p| p.name).collect::<Vec<_>>(), PASSES.to_vec());
        assert_eq!(PIPELINE[0].name, "merge");
        assert_eq!(PIPELINE[PIPELINE.len() - 1].name, "uruk");
    }

    // The uruk plan pass is scoped to Uruk builds: a program with no uruk
    // op records no plan, and its image is byte-identical to the one after
    // `strict` — that identity is what keeps the IR snapshot corpus stable.
    #[test]
    fn the_uruk_pass_is_a_noop_without_uruk_ops() {
        let mut structs = StructMap::new();
        let tu = parse(lex_source("[1 2 3] l!\n'l.length print\nret\n"), &mut structs, &Caps::unrestricted());
        let mut dumps = Vec::new();
        let p = compile_traced(vec![tu], vec!["main".to_string()], &[false], &[], &mut structs, |pass, p| {
            if pass == "strict" || pass == "uruk" {
                dumps.push((pass.to_string(), p.dump()));
            }
        })
        .expect("the pipeline accepts this program");
        assert!(p.uruk.is_none(), "no uruk op, no plan");
        assert_eq!(dumps[0].1, dumps[1].1, "the uruk pass changed a program it should not touch");
    }

    // The scope pass drops the Nops a folded shared read-modify-write leaves,
    // shifting every later pc. The numeric pcs stored in the program move
    // with them: a weave task's entry (its label's pc) and the init units'
    // entry points.
    #[test]
    fn stored_pcs_shift_with_the_nop_compaction() {
        let p = compile_src("0 cnt!\ncnt++\nweave\n  a:\n    ret 1 2 add\nrun\nprint\nret\n");
        let metas = p.ops().find_map(|i| if let Ins::Weave(m) = i { Some(m.clone()) } else { None }).expect("the weave lowers to one instruction");
        assert!(p.labels.values().any(|&l| l == metas[0].pc), "task entry {} is not a label pc: the body was shifted from under it", metas[0].pc);
        // two units: a fold in the first, an init unit after it
        let mut structs = StructMap::new();
        let main = parse(lex_source("0 cnt!\ncnt++\nret\n"), &mut structs, &Caps::unrestricted());
        let init = parse(lex_source("7 x!\nret\n"), &mut structs, &Caps::unrestricted());
        let p = compile(vec![main, init], vec!["main".to_string(), "bg".to_string()], &[false, true], &[], &mut structs).expect("both units compile");
        let [entry] = p.init_pcs[..] else { panic!("one init entry: {:?}", p.init_pcs) };
        assert!(matches!(p.ins[entry].op, Ins::PushI(7)), "the init thread enters at its own first instruction, got {:?}", p.ins[entry].op);
    }

    // SPEC "Declaration site": each TU's own top-level prefix declares
    // shared vars — an init unit publishes cross-thread state this way. The
    // merged program's single prefix scan sees only the first unit's.
    #[test]
    fn every_tus_top_level_prefix_declares_shared_vars() {
        let mut structs = StructMap::new();
        let main = parse(lex_source("go:\n  x print\n  ret\n"), &mut structs, &Caps::unrestricted());
        let init = parse(lex_source("1 x!\nret\n"), &mut structs, &Caps::unrestricted());
        let p = compile(vec![main, init], vec!["main".to_string(), "bg".to_string()], &[false, true], &[], &mut structs)
            .expect("an init unit's top-level assignment is a shared var");
        assert!(p.vars.contains(&"x".to_string()), "x is shared: {:?}", p.vars);
        assert!(p.ops().any(|i| matches!(i, Ins::SetV(n) if n == "x")) && p.ops().any(|i| matches!(i, Ins::GetV(n) if n == "x")), "both units resolve x to the shared var");
    }

    // `index` fills what the backends read per instruction: every literal
    // knows its start, and every instruction its call body.
    #[test]
    fn index_pairs_literals_and_assigns_bodies() {
        let mut structs = StructMap::new();
        let src = "[1 [2 3] { \"k\" [4] }] xs!\n2 'sq consume\nret\nsq: x!\n  ret x x mul\n";
        let tu = parse(lex_source(src), &mut structs, &Caps::unrestricted());
        let p = compile_one(tu, &mut structs);
        let lits: Vec<(usize, Ins)> = p.ins.iter().enumerate().filter(|(_, r)| matches!(r.op, Ins::ListLit | Ins::DictLit)).map(|(i, r)| (i, r.op.clone())).collect();
        assert_eq!(lits.len(), 4, "{:?}", p.ops().collect::<Vec<_>>());
        for (i, op) in &lits {
            let start = p.ins[*i].lit_start.expect("every literal is paired");
            assert!(start < *i, "the start precedes its literal");
            let paired_ok = match (&p.ins[start].op, op) {
                (Ins::ListStart, Ins::ListLit) | (Ins::DictStart, Ins::DictLit) => true,
                _ => false,
            };
            assert!(paired_ok, "literal at {} pairs with {:?} at {}", i, p.ins[start].op, start);
        }
        // nesting: postfix order completes inner literals first, so the last
        // literal is the outermost list and its start precedes every other
        let (last, _) = lits[lits.len() - 1];
        let outermost = p.ins[last].lit_start.unwrap();
        for (i, _) in &lits[..lits.len() - 1] {
            assert!(outermost < p.ins[*i].lit_start.unwrap() && *i < last);
        }
        // bodies: the top-level flow is body 0; a called label owns a frame
        // whose id is the label's own pc
        let sq = p.labels["main:sq"];
        assert!(p.ins[sq].body == sq && p.ins[sq + 1].body == sq && p.ins[sq + 2].body == sq && p.ins[sq + 3].body == sq);
        assert!(p.ins.iter().take(sq).all(|r| r.body == 0), "the top-level flow is body 0");
    }

    // The pipeline is a pure function of its inputs: two runs agree.
    #[test]
    fn compile_is_repeatable() {
        let a = compile_src("3 4 add print\nret\nsq: x!\n  ret x x mul\n");
        let b = compile_src("3 4 add print\nret\nsq: x!\n  ret x x mul\n");
        assert_eq!(format!("{:?}", a.ins), format!("{:?}", b.ins));
        assert_eq!(format!("{:?}", a.ins), format!("{:?}", b.ins), "instructions with their positions");
    }
}
