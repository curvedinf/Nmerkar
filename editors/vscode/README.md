# Nmerkar Language Support for VS Code

Syntax highlighting for Nmerkar source in both encodings: `.n` (text) and
`.nd` (dense glyphs). Covers the full v16.2 surface:

- all 199 live opcode mnemonics and their dense glyphs (control, directives,
  immediate operands, built-ins);
- labels, calls, package-qualified names, methods (`@Type name:`, `'recv.method`),
  variables (`name!`, `name#key`, `_#`, `name++`, `name+=`), destructuring;
- directives (`use` with `policy`/`allow`/`deny` clauses, `import`, `export`,
  `extern`, `mod`, `macro`, `struct`, `pub`, `weave ... run|save`);
- comments, strings/escapes, text numbers and l-space numbers, booleans, type
  keywords, type glyphs, immediate tag glyphs and dense syntax glyphs.

## Files

- `syntaxes/nmerkar.tmLanguage.json` — generated TextMate grammar; do not edit
  by hand.
- `scripts/generate-grammar.py` — reads `comp/src/lex.rs` (opcode slots,
  glyphs, v-space/l-space atoms, syntax glyphs) and writes the grammar.
- `scripts/build-vsix.py` — packages this folder as a `.vsix`.

## Develop

From the repository root:

```sh
python3 editors/vscode/scripts/generate-grammar.py
python3 editors/vscode/scripts/generate-grammar.py --check
python3 editors/vscode/scripts/build-vsix.py
```

## Install

Build the VSIX and install it from the editor's "Extensions: Install from
VSIX…" command, or with a VS Code-compatible CLI:

```sh
python3 editors/vscode/scripts/build-vsix.py
devin-desktop --install-extension editors/vscode/nmerkar-lang-0.1.0.vsix
```

Reload the editor window after installing. The built `.vsix` is ignored by
Git.
