# Security disclosure policy

Natural-language allowlist for the pre-commit security gate
(`agents/skills/triggered/security-hygiene-check/SKILL.md`). It records what
information may be disclosed, for what purpose, and under which conditions;
every file remains inspectable, and existing occurrence is not consent.

- **Standing permissions: none approved yet.** No disclosure scope has been
  recorded by the user, so every finding requires an explicit disposition
  (remove/redact, exclude from the commit, or retain as intentional) before
  committing.
- One-time dispositions and later standing permissions are recorded here at
  the scope the user approved, never broadened by inference, and without
  sensitive values.
- **2026-12-28 publication:** the user approved redacting the local home path
  in the Uruk goal note and the personal-looking username in the package
  fixture, and approved retaining the existing Git author/committer
  attribution for this publication. These are one-time dispositions, not a
  standing disclosure permission.
- **2026-12-29 web bundle:** the user approved redacting builder home and
  scratch prefixes in the generated WASM data and rebuilding `web/nk.js`.
  This is a one-time disposition for that artifact, not a standing permission.
- **2026-12-31 publication:** the user approved retaining the configured Git
  author/committer attribution for the new Nmerkar and oish-server commits.
  This is a one-time disposition for those commits, not a standing permission.
