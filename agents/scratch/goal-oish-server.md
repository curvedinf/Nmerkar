# Oish server modular app

## Active objective — 2026-12-31

- **Target:** `../oish-server`; preserve the existing repository and unrelated work. The requested layout is root-level feature directories, not a `modules/` parent.
- **Scope:** full local Oish domain with 14 persistent Uruk models, management HTML, JSON APIs, and supervised `nks` execution. No payments, scraping, external orders, or external quote substitution.
- **Implemented:** `main.n` startup plus `finance/`, `discovery/`, `pipeline/`, `business/`, `quotes/`, and `management/`; normalized `Snipe`/`Estimate` storage, dynamic `CatalogState`, pipeline transitions, business records, Lots, decisions, and local quotes. The Uruk frontend foundation adds pure client labels, `uruk.servops`, subscriptions, derived values, local models, optimistic rollback, and the `/pipeline/fe` proof. Full component/design-variant and weave-client projection phases remain proposed in `Uruk-FE.md`.
- **Compiler/Uruk fixes:** separate action parameter fields from supervised write grants; follow static helper writes; recognize casted Boolean write operands; merge child-seen rows during supervised commits; prefer the complete multi-TU Uruk label table for action recovery; allow component-local `show` names across handler frames. Regression coverage is in `comp/src/front/uruk.rs` and `extensions/uruk/tests/supervisor_create.sh` with its multi-TU fixture.
- **Verified locally:** `cargo test` (144 tests); full Uruk acceptance; existing browser/host/template gates; isolated `tests/smoke.sh`; and the headless-Chrome `tests/fe-proof.mjs` client/reactive/pipeline proof.
- **Constraints:** push authorization was granted on 2026-12-31. Privileged separate-UID switching remains unverified because root is unavailable; the unprivileged fail-closed identity gate passed in the full acceptance run.
- **Running candidate:** the supervised server is healthy on `127.0.0.1:8080` with 34 routes, the existing `data/oish.sqlite3`, trusted pipeline pool, and configured client module. The full smoke and FE proofs used isolated databases/ports.
- **Next:** publish the staged candidates; retain the remaining FE phases as explicit follow-up work.
