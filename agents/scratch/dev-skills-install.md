# Dev Skills installation record

- **Source:** https://github.com/curvedinf/dev-skills, revision `main`,
  commit `541480b5557351ee8945bea847b29d99e6354baf` (synced 2026-12-19).
  Prior pins: a740ada (2026-11-07), d175452 (2026-10-14), eec75da
  (2026-10-12, first install). Per-sync diffs live in Git history
  (fb7057c, 9923596, a418d61, and the commit carrying this record).
- **Scope:** project-wide (the user's explicit choice at each
  installation); destination
  `agents/skills/<passive|activated|triggered>/<name>/` at the Nmerkar root.
- **License:** MIT; `agents/skills/LICENSE` is upstream `LICENSE` verbatim
  (the copyright line follows upstream: `curvedinf` since 2026-10-14).
- **Self-improvement: enabled** — the user's explicit first-install opt-in,
  re-confirmed 2026-12-19; upstream's own declaration is never inherited.

## Current state (verified 2026-12-19)

- 22 skills (12 activated + 6 passive + 4 triggered), each with `SKILL.md`
  and an `agents/openai.yaml` adapter, plus `references/` and `scripts/`
  where present. Byte-identical to upstream `skills/` except the local
  divergences below; upstream `skills/.gitkeep` is not copied.
- Adapters: activated `policy.allow_implicit_invocation: false`; passive and
  triggered `true`.
- The host does not auto-register `agents/skills/`; skills are reached
  through the explicit links in `AGENTS.md`, which loads in a new session —
  a session opened before an update keeps the old instructions (reload).
- `AGENTS.md` "Dev Skills": category definitions, 22-row routing table,
  authoring conventions, scratch policy, context-paging opt-in, context
  compaction, pre-commit security gate, self-improvement, reference
  libraries. Links are rewritten `skills/…` → `agents/skills/…`. Upstream's
  "Installation" and "Skill selection" prose is not imported (installation =
  this record; selection = the routing table).
- Wiring: `agents/scratch/` is Git-versioned with `index.md` and holds
  `timers.json` (`maintain-scratch`, 7 days; upstream completion
  history never imported); `security-policy.md` as a strict baseline (no
  upstream disclosure permissions imported); `/agents/tmp/`,
  `/agents/context-paging/`, and `__pycache__/` in `.gitignore`.
- Context paging: subscribed (registry `harness: generic`;
  `cp_subscribed.py` exits 0), so the opt-in's gate 1 holds. Capture is not
  live in every harness: `context.db` holds messages from 2026-11-12 to
  2026-11-15 only, and the OpenCode session of 2026-12-19 was not captured —
  `cp_search.py` cannot recover sessions the hooks do not see.

## AGENTS.md prose is a condensed adaptation

The Dev Skills prose is reworded and hard-wrapped, not verbatim upstream;
its substance matches upstream through 541480b. Upstream clauses
deliberately absent: the skill-authoring format rules (frontmatter fields,
category analogies, adapter semantics), the four Skill-selection groupings,
"Marketing remains evidence-driven, without exaggeration", the scratch
retention preamble ("Retain only resumption state …", "completed tasks
usually need no note", "Read-only task scope still applies"), "never
force-add" for `agents/tmp/`, "Explicit refinement requests still apply",
and the timer-completion sentences. The skill bodies carry all of these.
Decide per clause whether to import one; their absence is not a merge gap.

## Local divergences to preserve (reconcile on each sync)

Upstream through 541480b leaves these passages untouched; each file differs
from upstream by exactly one sentence.

- `activated/install-dev-skills` step 4 — the installation record is
  current state: replace superseded state instead of appending a per-sync
  narrative. Evidence: the syncs of 2026-10-12, 10-14, and 11-07 each
  appended a narrative while the record's header went stale (20 skills
  listed, 22 installed).
- `activated/coordinate-work` step 3 — identity-verification baselines come
  from a frozen source snapshot under concurrent edits. Evidence: a
  byte-identity check was contaminated by a parallel contributor's edit to a
  shared artifact during SPEC/compiler work (2026-10-12).
- `activated/diagnose-and-repair` step 4 — a static corpus scan does not
  establish value-level claims (which operand types reach a changed path);
  behavioral gates do. Evidence: emitted-C/target representation gaps
  surfaced only at execution during the v15.1 string-arithmetic work
  (commit 2dc045f).
- `passive/testing-doctrine` "Selection and evidence" — a negative
  expectation names the failure class (diagnostic, exit code, message).
  Evidence: the parity suite's `neg_cycle.n` gate ("must be rejected")
  passed while the compiler panicked with exit 101 on a legal weave, hiding
  the defect (2026-12-20).
- `passive/evidence-discipline` — a differential check gets its positive
  control (the same candidate on both sides) before its differences are
  read. Evidence: three old-vs-new comparisons in the 2026-12 refactor
  reported every case different because of the harness itself (a relative
  binary path after `cd`, uninterpreted `\n` in generated inputs, a stale
  binary), each first read as a regression.
- `passive/testing-doctrine` "Selection and evidence" — a new or changed
  check is seen failing once before its pass counts, and a disagreement
  between a check and its expectation is settled by instrumenting, not by
  moving the expectation. Evidence: the Uruk host gates (2026-12-20) — four
  checks passed without exercising what they named (a memory soak whose
  `curl` posted to the pages and fetched the action, a store check issued
  after the server had stopped, a match against an empty pattern, a fixture
  op comparing the stack after its own push), and expectations were moved
  to a regressed output once: the renderer's event attribute lost a bracket
  level, two HTTP suites were "fixed" to match it and went green, and every
  page's bindings stayed inert until a browser suite ran the page.
- `passive/evidence-discipline` — a filter over a check's output gets a
  known-positive too. Evidence: a line-range filter over compiler
  diagnostics keyed on the file-name field and reported none for 69
  (2026-12-20).

## Conflicts

- testing-doctrine's cadence/nightly/release assumptions vs. Nmerkar's
  "Testing" section (manual gates): repository sections win, as the "Dev
  Skills" intro states.
- git-discipline's publication defaults vs. the standing rule that
  Git-mutating commands require explicit user authorization: user/harness
  policy wins. Its pre-commit security-hygiene step is subject to the same
  precedence.
- Upstream declares `Self-improvement: enabled.` in its own AGENTS.md; the
  local declaration comes from the user only.

## Sync procedure

1. Clone upstream into ignored `agents/tmp/`; resolve the commit; read
   `git diff <pinned>..<tip>`.
2. Before overwriting, diff the local tree against the pinned revision's
   `skills/` — the expected differences are exactly the three sentences
   above, `.gitkeep`, and `LICENSE`. Inspect any other same-name collision
   first.
3. Copy complete changed skill folders (never upstream `.git`,
   `agents/scratch/`, `docs/`, `README.md`, `.github/`); refresh `LICENSE`.
4. Merge the `AGENTS.md` delta into "Dev Skills" and the subsections the
   installer mandates, adapting links; update the pinned commit.
5. Execute the context-paging opt-in gates and the `maintain-scratch` check.
6. Verify: inventory equals upstream per category; frontmatter `name` and
   `metadata.category` match the directory; adapter flags; relative links
   resolve; `python3 -m py_compile` over every script; `cp_subscribed.py`.
   Remove the clone. Report the reload requirement.
