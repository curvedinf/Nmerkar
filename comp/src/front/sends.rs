//! The `sends` pass. A bare migrated token (`l.length`) is a selector+send
//! pair; once every user method is known (after merge), a pair with no user
//! override for its selector specializes back to the direct helper call —
//! the same machine code as before the migration. It runs before the arity
//! checker because it elides the pair's transient stack effect.

use crate::ast::{Ins, Program};
use crate::diag::Diagnostic;

use super::Ctx;

/// The pass entry the pipeline runs. It cannot fail: a pair either has a
/// user override (it stays a dispatch) or a known helper (it becomes a call).
pub fn run(p: &mut Program, _cx: &Ctx) -> Result<(), Diagnostic> {
    crate::parse::specialize_builtin_sends(p);
    // Uruk gives `apply` a scoped meaning for an `on` target.  Rewrite only
    // in programs that use an Uruk op; ordinary list-function apply keeps the
    // core helper and its snapshots unchanged.
    if p.ops().any(|i| matches!(i, Ins::Simple(h) if h.starts_with("op_uruk_"))) {
        for ins in &mut p.ins {
            if matches!(&ins.op, Ins::Simple(h) if *h == "op_apply") {
                ins.op = Ins::Simple("op_uruk_apply");
            }
        }
    }
    Ok(())
}
