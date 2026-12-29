//! The `aliases` pass. A use alias whose package content is already compiled
//! under another alias is twinned: every mangled label and qualified struct
//! gets a second name (SPEC "Packages", use aliases).

use crate::ast::Program;
use crate::diag::Diagnostic;

use super::Ctx;

/// The pass entry the pipeline runs. It cannot fail: twinning only adds names.
pub fn run(p: &mut Program, cx: &Ctx) -> Result<(), Diagnostic> {
    for t in cx.twins() {
        crate::pkg::register_extra_aliases(p, &mut cx.structs_mut(), t.alias, t.extras);
    }
    Ok(())
}
