# Nmerkar Language Support for VS Code / Devin

Syntax highlighting for Nmerkar source in both encodings: `.n` (text) and
`.nd` (dense glyphs).

## Coverage

- all 199 live core ops (control flow, directives, immediates, built-ins) and
  every dense opcode glyph;
- extension ops declared by repository extensions (`extensions/**/*.nkext`,
  currently Uruk's `model`, `page`, `api`, `read`, `write`, `show`, `action`,
  `html`, `serve`, `worker`, `on`, `job`, `every`, `status`, `result`,
  `events`, `cancel`, `input`, `me`, `public`) as well as `ext.op` / `uruk.op`
  spellings;
- labels and calls (`name:`, `'label`, `'alias:label`, `'recv.method`), method
  declarations (`@Type name:`), and bare label references used as fn cells
  (`advanceFlip action`, `5 body for`) resolved by the semantic token provider;
- label parameter binds (`name!`, `_!`) and their reads, including weave task
  inputs;
- variables (`name!`, `name`), destructuring (`name#key`, `_#`), increments
  (`name++`, `name+=`);
- directives (`use` with `policy`/`allow`/`deny` clauses, `import`, `export`,
  `extern`, `mod`, `macro`, `struct`, `pub`, `weave ... run|save`, `entry:`);
- comments, strings and escapes, text numbers, l-space numbers, booleans, type
  keywords, type glyphs, dense tag/syntax glyphs, and delimiter glyphs.

Scopes carry an outer fallback plus an inner semantic scope so functions,
calls, built-in/extension ops and parameters remain visibly colored in themes
with limited TextMate mappings (such as Visual Studio 2017 Light - C/C++).

## Files

- `syntaxes/nmerkar.tmLanguage.json` — generated TextMate grammar.
- `nmerkar-data.json` — generated runtime data for the label scanner.
- `extension.js` — semantic-token provider for bare label references and label
  parameters.
- `label-tokens.js` — pure text/dense label scanner (unit-testable without
  VS Code).
- `scripts/generate-grammar.py` — reads `comp/src/lex.rs` and
  `extensions/**/*.nkext` to regenerate the grammar and data.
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
devin-desktop --install-extension editors/vscode/nmerkar-lang-0.2.0.vsix
```

Reload the editor window after installing. The built `.vsix` is ignored by
Git.
