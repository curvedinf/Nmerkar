# Scratch index

- [Oish server modular app](goal-oish-server.md): the root-level modular Uruk
  application, its 14 models, supervised runtime fixes, and remaining verification.
- [Extensions system + Uruk](goal-extensions-uruk.md): the extension
  mechanism (ops declared in manifests with C/JS fragments) and Uruk, the
  HTTP/durable-work/live-HTML framework built as its first extension —
  decisions, nine milestones with their proofs, acceptance list.
- [Refactor follow-ups](goal-refactor.md): what is still open after the
  2026-12 refactor — unverified CI, the in-flight `wc` gate, a strictness
  gap on `while`, known cross-target divergences; the work itself is
  complete and uncommitted.
- [Dev Skills installation](dev-skills-install.md): source revision, current
  state, local divergences to preserve, conflicts, sync procedure;
  self-improvement enabled.
- [Security disclosure policy](security-policy.md): standing permissions for
  the pre-commit security gate (currently none approved — every finding needs
  an explicit disposition).
- [timers.json](timers.json): shared time-triggered-skill timer state
  (maintain-scratch, 7-day interval).

Durable project working notes belong here and are included in Git. Organize
records by goal or topic and link them from this index as they are created.
Disposable files belong in the ignored `../tmp/` directory.
