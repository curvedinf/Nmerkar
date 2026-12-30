#!/usr/bin/env python3
"""Generate the Nmerkar TextMate grammar from the compiler's lex tables.

The opcode names, mnemonics, glyphs, v-space/l-space atoms, type glyphs and
syntax glyphs are read from comp/src/lex.rs so the syntax highlighter stays
in lockstep with the compiler's 199 live opcodes and both source encodings
(.n text and .nd dense).

Usage:
    python3 editors/vscode/scripts/generate-grammar.py
    python3 editors/vscode/scripts/generate-grammar.py --check
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve()
REPO = SCRIPT.parents[3]
LEX_RS = REPO / "comp" / "src" / "lex.rs"
OUT_JSON = SCRIPT.parents[1] / "syntaxes" / "nmerkar.tmLanguage.json"
OUT_DATA = SCRIPT.parents[1] / "nmerkar-data.json"
EXTENSIONS_DIR = REPO / "extensions"

# ---------------------------------------------------------------------------
# Read the compiler's tables (single source of truth)
# ---------------------------------------------------------------------------


def parse_u32_array(src: str, const: str) -> list[int]:
    m = re.search(rf"pub const {const}: \[u32; \d+\] = \[(.*?)\];", src, re.S)
    if not m:
        raise SystemExit(f"could not find {const} in {LEX_RS}")
    body = re.sub(r"//[^\n]*", "", m.group(1))
    return [int(tok, 0) for tok in re.findall(r"0x[0-9A-Fa-f]+|\b0\b", body)]


def parse_char_const(src: str, name: str) -> str:
    m = re.search(rf"pub const {name}: char = '\\u\{{([0-9A-Fa-f]+)\}}';", src)
    if not m:
        raise SystemExit(f"could not find char const {name} in {LEX_RS}")
    return chr(int(m.group(1), 16))


def parse_int_const(src: str, name: str) -> int:
    m = re.search(rf"pub const {name}: u32 = (0x[0-9A-Fa-f]+);", src)
    if not m:
        raise SystemExit(f"could not find u32 const {name} in {LEX_RS}")
    return int(m.group(1), 16)


def load_lex():
    src = LEX_RS.read_text()

    m = re.search(r"pub const OP_NAMES: \[&str; 222\] = \[(.*?)\];", src, re.S)
    if not m:
        raise SystemExit(f"could not find OP_NAMES in {LEX_RS}")
    names = re.findall(r'"([^"]*)"', m.group(1))
    if len(names) != 222:
        raise SystemExit(f"expected 222 OP_NAMES slots, found {len(names)}")

    glyphs = parse_u32_array(src, "OP_GLYPHS")
    v_space = parse_u32_array(src, "V_SPACE")
    l_space = parse_u32_array(src, "L_SPACE")
    if len(glyphs) != 222 or len(v_space) != 64 or len(l_space) != 64:
        raise SystemExit("unexpected table sizes in lex.rs")

    m = re.search(
        r"pub fn text_mnemonic\(idx: usize\) -> &'static str \{(.*?)\n\}", src, re.S
    )
    if not m:
        raise SystemExit(f"could not find text_mnemonic in {LEX_RS}")
    body = m.group(1)
    mapping: dict[str, str] = {}
    for arm in re.finditer(r'((?:"[^"]+"\s*(?:\|\s*)?)+)=>\s*"([^"]*)"', body):
        rhs = arm.group(2)
        for key in re.findall(r'"([^"]*)"', arm.group(1)):
            mapping[key] = rhs

    live = []
    for i, name in enumerate(names):
        if name.startswith("~"):
            continue
        mn = mapping.get(name)
        if mn is None or mn == "~retired":
            raise SystemExit(f"no text mnemonic for live opcode {i} {name}")
        if glyphs[i] == 0:
            raise SystemExit(f"no dense glyph for live opcode {i} {name}")
        live.append((i, name, mn, glyphs[i]))
    if len(live) != 199:
        raise SystemExit(f"expected 199 live opcodes, found {len(live)}")
    words = [mn for _, _, mn, _ in live if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", mn)]
    if len(set(words)) != len(words):
        raise SystemExit("duplicate live text mnemonics")
    if not all(
        mn == "'" or re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", mn)
        for _, _, mn, _ in live
    ):
        raise SystemExit("unexpected punctuation mnemonic in live opcodes")

    syntax = {
        "label_def": parse_char_const(src, "GLYPH_LABEL_DEF"),
        "anon_def": parse_char_const(src, "GLYPH_ANON_DEF"),
        "tag_sizeof": parse_char_const(src, "GLYPH_TAG_SIZEOF"),
        "tag_offset": parse_char_const(src, "GLYPH_TAG_OFFSET"),
        "tag_objsize": parse_char_const(src, "GLYPH_TAG_OBJSIZE"),
        "tag_cast": parse_char_const(src, "GLYPH_TAG_CAST"),
        "method": parse_char_const(src, "GLYPH_METHOD"),
    }
    delim_base = parse_int_const(src, "DELIM_BASE")
    type_base = parse_int_const(src, "TYPE_BASE")
    return {
        "live": live,
        "v_space": v_space,
        "l_space": l_space,
        "syntax": syntax,
        "delims": "".join(chr(delim_base + i) for i in range(9)),
        "type_glyphs": "".join(chr(type_base + i) for i in range(8)),
    }


# ---------------------------------------------------------------------------
# Grammar construction
# ---------------------------------------------------------------------------


def char_class(chars: str) -> str:
    chars = "".join(sorted(set(chars), key=ord))
    for c in chars:
        if c in "\\]-^[":
            raise SystemExit(f"unprintable character in generated class: {c!r}")
    return "[" + chars + "]"


def word_pattern(words: set[str]) -> str:
    alts = "|".join(re.escape(w) for w in sorted(words, key=lambda w: (-len(w), w)))
    return rf"(?<![A-Za-z0-9_])(?:{alts})(?![A-Za-z0-9_])"


def load_extension_ops() -> set[str]:
    """Read op names declared by production extensions (extensions/**/*.nkext)."""
    ops: set[str] = set()
    if EXTENSIONS_DIR.is_dir():
        for manifest in sorted(EXTENSIONS_DIR.rglob("*.nkext")):
            for line in manifest.read_text().splitlines():
                m = re.match(r"^op\s+([A-Za-z][A-Za-z0-9_]*)\s+\S+\s+\S+", line.strip())
                if m:
                    ops.add(m.group(1))
    return ops


DIRECTIVE_WORDS = {
    "use",
    "mod",
    "pub",
    "export",
    "extern",
    "import",
    "macro",
    "struct",
    "weave",
}
CONTROL_WORDS = {
    "if",
    "if_else",
    "while",
    "for",
    "break",
    "continue",
    "ret",
    "try",
    "retry",
    "spawn",
    "shutdown",
    "entry",
    "run",
    "save",
}

# Scopes are chosen so every language category is visibly colored even in
# themes that only map older/simpler TextMate scopes (e.g. the C/C++ theme).
# A space-separated name pushes multiple scopes; a theme with a rule for the
# inner semantic scope uses it, otherwise it falls back to the outer palette
# scope.
SCOPE = {
    "comment": "comment.line.semicolon.nmerkar",
    "string": "string.quoted.double.nmerkar",
    "string_begin": "punctuation.definition.string.begin.nmerkar",
    "string_end": "punctuation.definition.string.end.nmerkar",
    "escape": "constant.character.escape.nmerkar",
    "number": "constant.numeric.nmerkar",
    "bool": "constant.language.boolean.nmerkar",
    "type": "storage.type.nmerkar",
    "type_name": "entity.name.type.nmerkar",
    "variable": "variable.other.nmerkar",
    "member": "variable.other.member.nmerkar variable.parameter.nmerkar",
    "wildcard": "variable.language.nmerkar",
    "function": "entity.name.function.operator.nmerkar support.function.nmerkar",
    "function_member": "entity.name.function.operator.nmerkar support.function.method.nmerkar",
    "namespace": "entity.name.type.namespace.nmerkar",
    "builtin": "entity.name.tag.nmerkar support.function.builtin.nmerkar",
    "extension_op": "entity.name.tag.nmerkar support.function.extension.nmerkar",
    "control": "keyword.control.nmerkar",
    "directive": "keyword.other.directive.nmerkar",
    "immediate": "entity.name.tag.nmerkar support.function.builtin.nmerkar",
    "call": "keyword.other.call.nmerkar",
    "assign": "keyword.other.assignment.nmerkar",
    "destructure": "keyword.other.destructure.nmerkar",
    "anon": "storage.type.function.nmerkar",
    "label_colon": "punctuation.definition.label.nmerkar",
    "colon": "punctuation.separator.colon.nmerkar",
    "dot": "punctuation.separator.dot.nmerkar",
    "comma": "punctuation.separator.comma.nmerkar",
    "arrow": "punctuation.separator.arrow.nmerkar",
    "bracket_begin": "punctuation.section.brackets.begin.nmerkar",
    "bracket_end": "punctuation.section.brackets.end.nmerkar",
    "brace_begin": "punctuation.section.braces.begin.nmerkar",
    "brace_end": "punctuation.section.braces.end.nmerkar",
    "paren_begin": "punctuation.section.parens.begin.nmerkar",
    "paren_end": "punctuation.section.parens.end.nmerkar",
    "decorator": "punctuation.definition.method.nmerkar",
    "delimiter": "punctuation.definition.delimiter.nmerkar",
    "symbol": "constant.language.nmerkar support.constant.nmerkar",
    "capability": "constant.language.nmerkar support.constant.capability.nmerkar",
}


def build_grammar(data, extension_ops: set[str]) -> dict:
    live = data["live"]
    v_chars = "".join(chr(cp) for cp in data["v_space"])
    l_chars = "".join(chr(cp) for cp in data["l_space"])
    v_cls = char_class(v_chars)
    l_cls = char_class(l_chars)
    S = data["syntax"]

    label_def = S["label_def"]
    anon_def = S["anon_def"]
    tag_sizeof = S["tag_sizeof"]
    tag_offset = S["tag_offset"]
    tag_objsize = S["tag_objsize"]
    tag_cast = S["tag_cast"]
    method_glyph = S["method"]

    # ---- classify live opcodes -------------------------------------------
    live_words = [mn for _, _, mn, _ in live if mn != "'"]
    immediate_live_words = {mn for mn in live_words if mn.startswith("_")}
    all_word_ops = set(live_words)
    extra_immediate_words = {"_array", "_tensor"}  # text lexer's immediate spellings
    immediate_words = immediate_live_words | extra_immediate_words
    directive_words = DIRECTIVE_WORDS & all_word_ops
    control_words = CONTROL_WORDS & all_word_ops
    if len(directive_words) != len(DIRECTIVE_WORDS):
        raise SystemExit("directive word missing from live opcodes")
    if len(control_words) != len(CONTROL_WORDS):
        raise SystemExit("control word missing from live opcodes")
    builtin_words = all_word_ops - directive_words - control_words - immediate_live_words
    if not builtin_words:
        raise SystemExit("no builtin opcode words")
    core_reserved = (
        all_word_ops
        | extra_immediate_words
        | {"int", "float", "ptr", "handle", "byte", "bool", "true", "false"}
    )
    extension_words = set(extension_ops)
    clashes = extension_words & core_reserved
    if clashes:
        raise SystemExit(f"extension op clashes with core words: {sorted(clashes)}")

    glyph_cat: dict[str, list[str]] = {
        "call": [],
        "control": [],
        "directive": [],
        "immediate": [],
        "builtin": [],
    }
    call_glyphs: list[str] = []
    for _, _, mn, cp in live:
        ch = chr(cp)
        if mn == "'":
            cat = "call"
            call_glyphs.append(ch)
        elif mn in directive_words:
            cat = "directive"
        elif mn in control_words:
            cat = "control"
        elif mn in immediate_live_words:
            cat = "immediate"
        else:
            cat = "builtin"
        glyph_cat[cat].append(ch)
    if len(call_glyphs) != 1:
        raise SystemExit("expected exactly one CALL glyph")
    call_glyph = call_glyphs[0]

    ident = r"[A-Za-z][A-Za-z0-9_]*"
    qual_ident = rf"(?:{ident}:)?{ident}"
    qstr = r'"(?:[^"\\]|\\.)*"'
    cap_tok = r"(?:\*|proc|fs\.read|fs\.write|ffi\.use|ffi\.import|raw\.syscall|raw\.mem|host\.argv|[a-z][a-z0-9]*(?:\.[a-z0-9*]+)+)"
    cap_list = rf"(?:[ \t]+{cap_tok})+"

    import_glyph = next(chr(cp) for _, name, _, cp in live if name == "IMPORT")
    export_glyph = next(chr(cp) for _, name, _, cp in live if name == "EXPORT")
    extern_glyph = next(chr(cp) for _, name, _, cp in live if name == "EXTERN")
    mod_glyph = next(chr(cp) for _, name, _, cp in live if name == "MOD")
    use_glyph = next(chr(cp) for _, name, _, cp in live if name == "USE")
    macro_glyph = next(chr(cp) for _, name, _, cp in live if name == "MACRO")
    struct_glyph = next(chr(cp) for _, name, _, cp in live if name == "STRUCT")
    wrun_glyph = next(chr(cp) for _, name, _, cp in live if name == "WRUN")
    setv_glyph = next(chr(cp) for _, name, _, cp in live if name == "SETV")

    repo: dict[str, dict] = {}

    # ---- comments and strings -------------------------------------------
    repo["comments"] = {
        "patterns": [{"name": SCOPE["comment"], "begin": ";", "end": "$"}]
    }
    repo["strings"] = {
        "patterns": [
            {
                "name": SCOPE["string"],
                "begin": '"',
                "end": '"',
                "beginCaptures": {"0": {"name": SCOPE["string_begin"]}},
                "endCaptures": {"0": {"name": SCOPE["string_end"]}},
                "patterns": [
                    {
                        "name": SCOPE["escape"],
                        "match": r'\\(?:[ntr0\\"]|.)',
                    }
                ],
            }
        ]
    }

    # ---- dense encoding ---------------------------------------------------
    repo["dense-delimiters"] = {
        "patterns": [
            {"name": SCOPE["delimiter"], "match": char_class(data["delims"])}
        ]
    }

    struct_body_patterns = [
        {"include": "#comments"},
        {
            "match": rf"({ident})(:)((?:{ident}:)?{ident})(,?)",
            "captures": {
                "1": {"name": SCOPE["member"]},
                "2": {"name": SCOPE["colon"]},
                "3": {"name": SCOPE["type"]},
                "4": {"name": SCOPE["comma"]},
            },
        },
        {"match": ",", "name": SCOPE["comma"]},
    ]
    repo["struct-body"] = {"patterns": struct_body_patterns}

    repo["directives"] = {
        "patterns": [
            # struct (text) -- region so field:type is not mistaken for a label
            {
                "begin": rf"(?<![A-Za-z0-9_])(struct)[ \t]+({ident})[ \t]*(\{{)",
                "beginCaptures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["type_name"]},
                    "3": {"name": SCOPE["brace_begin"]},
                },
                "end": r"(\})",
                "endCaptures": {"1": {"name": SCOPE["brace_end"]}},
                "patterns": [{"include": "#struct-body"}],
            },
            # struct (dense): STRUCT glyph + ASCII struct name + { ... }
            {
                "begin": rf"({struct_glyph})[ \t]*({ident})[ \t]*(\{{)",
                "beginCaptures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["type_name"]},
                    "3": {"name": SCOPE["brace_begin"]},
                },
                "end": r"(\})",
                "endCaptures": {"1": {"name": SCOPE["brace_end"]}},
                "patterns": [{"include": "#struct-body"}],
            },
            # @Type method: @Point area:
            {
                "match": rf"(?<![A-Za-z0-9_])(@)({ident})[ \t]+({ident})(:)",
                "captures": {
                    "1": {"name": SCOPE["decorator"]},
                    "2": {"name": SCOPE["type_name"]},
                    "3": {"name": SCOPE["function"]},
                    "4": {"name": SCOPE["label_colon"]},
                },
            },
            # @Type fallback
            {
                "match": rf"(?<![A-Za-z0-9_])(@)({ident})",
                "captures": {
                    "1": {"name": SCOPE["decorator"]},
                    "2": {"name": SCOPE["type_name"]},
                },
            },
            # entry: is a directive spelling, not a called label
            {
                "match": rf"(?<![A-Za-z0-9_])(entry)(:)(?![A-Za-z0-9_:])",
                "captures": {
                    "1": {"name": SCOPE["control"]},
                    "2": {"name": SCOPE["label_colon"]},
                },
            },
            # run <terminal> at end of line (text)
            {
                "match": rf"(?<![A-Za-z0-9_])(run)[ \t]+({ident})(?=[ \t]*(?:;.*)?$)",
                "captures": {
                    "1": {"name": SCOPE["control"]},
                    "2": {"name": SCOPE["function"]},
                },
            },
            # dense run glyph + glued v-run terminal
            {
                "match": rf"({wrun_glyph})({v_cls}+)",
                "captures": {
                    "1": {"name": SCOPE["control"]},
                    "2": {"name": SCOPE["function"]},
                },
            },
            # use [alias] "source" [policy P] [allow caps] [deny caps]
            {
                "match": (
                    r"(?<![A-Za-z0-9_])(use)(?![A-Za-z0-9_])"
                    rf"(?:[ \t]+({ident})(?=[ \t]+{qstr}))?"
                    rf"[ \t]+({qstr})"
                    rf"(?:[ \t]+(policy)[ \t]+({ident}))?"
                    rf"(?:[ \t]+(allow)({cap_list}))?"
                    rf"(?:[ \t]+(deny)({cap_list}))?"
                ),
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["namespace"]},
                    "3": {"name": SCOPE["string"]},
                    "4": {"name": SCOPE["directive"]},
                    "5": {"name": SCOPE["symbol"]},
                    "6": {"name": SCOPE["directive"]},
                    "7": {"name": SCOPE["capability"]},
                    "8": {"name": SCOPE["directive"]},
                    "9": {"name": SCOPE["capability"]},
                },
            },
            # dense use glyph + string
            {
                "match": rf"({use_glyph})[ \t]*({qstr})",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["string"]},
                },
            },
            # import c"name"(params)->ret (text)
            {
                "match": (
                    rf"(?<![A-Za-z0-9_])(import)[ \t]+(c)"
                    rf"({qstr})(\()([^)]*)(\))(-?>)([A-Za-z_][A-Za-z0-9_]*)"
                ),
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["directive"]},
                    "3": {"name": SCOPE["function"]},
                    "4": {"name": SCOPE["paren_begin"]},
                    "5": {"name": SCOPE["type"]},
                    "6": {"name": SCOPE["paren_end"]},
                    "7": {"name": SCOPE["arrow"]},
                    "8": {"name": SCOPE["type"]},
                },
            },
            # import (dense): IMPORT glyph + c"name"(params)->ret
            {
                "match": (
                    rf"({import_glyph})[ \t]*(c)[ \t]*({qstr})[ \t]*(\()"
                    rf"([^)]*)(\))[ \t]*(-?>)[ \t]*([A-Za-z_][A-Za-z0-9_]*)"
                ),
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["directive"]},
                    "3": {"name": SCOPE["function"]},
                    "4": {"name": SCOPE["paren_begin"]},
                    "5": {"name": SCOPE["type"]},
                    "6": {"name": SCOPE["paren_end"]},
                    "7": {"name": SCOPE["arrow"]},
                    "8": {"name": SCOPE["type"]},
                },
            },
            # export/extern/mod "name" (text)
            {
                "match": rf"(?<![A-Za-z0-9_])(export|extern|mod)(?![A-Za-z0-9_])[ \t]+({qstr})",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["string"]},
                },
            },
            # export/extern/mod glyph + "name" (dense)
            {
                "match": rf"({export_glyph}|{extern_glyph}|{mod_glyph})[ \t]*({qstr})",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["string"]},
                },
            },
            # macro name { ... } (text; body uses normal top-level rules)
            {
                "match": rf"(?<![A-Za-z0-9_])(macro)[ \t]+({ident})[ \t]*(\{{)",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["function"]},
                    "3": {"name": SCOPE["brace_begin"]},
                },
            },
            # macro (dense)
            {
                "match": rf"({macro_glyph})[ \t]*({ident})[ \t]*(\{{)",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["function"]},
                    "3": {"name": SCOPE["brace_begin"]},
                },
            },
        ]
    }

    repo["dense-tags"] = {
        "patterns": [
            {
                "match": rf"({tag_offset})[ \t]*({qual_ident})(\.)({ident})",
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type_name"]},
                    "3": {"name": SCOPE["dot"]},
                    "4": {"name": SCOPE["member"]},
                },
            },
            {
                "match": rf"({tag_sizeof})[ \t]*({qual_ident})",
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type_name"]},
                },
            },
            {
                "match": rf"({tag_objsize}|{tag_cast})[ \t]*({qual_ident})",
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type_name"]},
                },
            },
            {
                "match": rf"({method_glyph})[ \t]*({ident})",
                "captures": {
                    "1": {"name": SCOPE["directive"]},
                    "2": {"name": SCOPE["type_name"]},
                },
            },
            {
                "match": char_class(tag_sizeof + tag_offset + tag_objsize + tag_cast),
                "name": SCOPE["immediate"],
            },
            {"match": method_glyph, "name": SCOPE["directive"]},
        ]
    }

    repo["dense-call"] = {
        "patterns": [
            {
                "match": rf"({call_glyph})[ \t]*({anon_def})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["anon"]},
                },
            },
            {
                "match": rf"({call_glyph})[ \t]*({ident})(\.)({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["variable"]},
                    "3": {"name": SCOPE["dot"]},
                    "4": {"name": SCOPE["function_member"]},
                },
            },
            {
                "match": rf"({call_glyph})[ \t]*({ident})(:)({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["namespace"]},
                    "3": {"name": SCOPE["colon"]},
                    "4": {"name": SCOPE["function"]},
                },
            },
            {
                "match": rf"({call_glyph})[ \t]*({v_cls}+)",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["function"]},
                },
            },
            {
                "match": rf"({call_glyph})[ \t]*({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["function"]},
                },
            },
        ]
    }

    repo["dense-vspace"] = {
        "patterns": [
            {
                "match": rf"({v_cls}+)[ \t]*({label_def})",
                "captures": {
                    "1": {"name": SCOPE["function"]},
                    "2": {"name": SCOPE["label_colon"]},
                },
            },
            {
                "match": rf"({v_cls}+)[ \t]*(!|{setv_glyph})",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["assign"]},
                },
            },
            {
                "match": rf"({v_cls}+)[ \t]*(#)([A-Za-z_][A-Za-z0-9_]*)?",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["destructure"]},
                    "3": {"name": SCOPE["member"]},
                },
            },
            {
                "match": rf"({v_cls}+)[ \t]*(\+\+|\+=)",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["assign"]},
                },
            },
            {"match": rf"({v_cls}+)", "name": SCOPE["variable"]},
        ]
    }

    repo["dense-numbers"] = {
        "patterns": [
            {
                "name": SCOPE["number"],
                "match": rf"-?{l_cls}+(?:\.{l_cls}+)?(?:e-?{l_cls}+)?",
            }
        ]
    }

    repo["numbers"] = {
        "patterns": [
            {
                "name": SCOPE["number"],
                "match": (
                    r"(?<![A-Za-z0-9_])-?(?:0[xX][0-9a-fA-F_]+|"
                    r"[0-9][0-9_]*(?:\.[0-9_]*)?(?:[eE][+-]?[0-9_]+)?)"
                    r"(?![A-Za-z0-9_])"
                ),
            }
        ]
    }

    repo["dense-type-glyphs"] = {
        "patterns": [
            {
                "name": SCOPE["type"],
                "match": char_class(data["type_glyphs"]),
            }
        ]
    }

    glyph_scopes = {
        "call": SCOPE["call"],
        "control": SCOPE["control"],
        "directive": SCOPE["directive"],
        "immediate": SCOPE["immediate"],
        "builtin": SCOPE["builtin"],
    }
    op_glyph_patterns = []
    seen_glyphs = 0
    for cat in ("call", "control", "directive", "immediate", "builtin"):
        chars = glyph_cat[cat]
        seen_glyphs += len(chars)
        if chars:
            op_glyph_patterns.append(
                {"name": glyph_scopes[cat], "match": char_class("".join(chars))}
            )
    if seen_glyphs != 199:
        raise SystemExit(f"classified {seen_glyphs} live glyphs, expected 199")
    repo["dense-op-glyphs"] = {"patterns": op_glyph_patterns}

    repo["dense-syntax-glyphs"] = {
        "patterns": [
            {"match": anon_def, "name": SCOPE["anon"]},
            {"match": label_def, "name": SCOPE["label_colon"]},
            {
                "match": char_class(tag_sizeof + tag_offset + tag_objsize + tag_cast),
                "name": SCOPE["immediate"],
            },
            {"match": method_glyph, "name": SCOPE["directive"]},
        ]
    }

    # ---- text call forms (also dense method quotes) ----------------------
    repo["calls"] = {
        "patterns": [
            {
                "match": r"(')(:)",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["anon"]},
                },
            },
            {
                "match": rf"(')({ident})(\.)({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["variable"]},
                    "3": {"name": SCOPE["dot"]},
                    "4": {"name": SCOPE["function_member"]},
                },
            },
            {
                "match": rf"(')({ident})(:)({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["namespace"]},
                    "3": {"name": SCOPE["colon"]},
                    "4": {"name": SCOPE["function"]},
                },
            },
            {
                "match": rf"(')({ident})",
                "captures": {
                    "1": {"name": SCOPE["call"]},
                    "2": {"name": SCOPE["function"]},
                },
            },
            {"match": "'", "name": SCOPE["call"]},
        ]
    }

    # ---- text immediate operands -----------------------------------------
    repo["immediates"] = {
        "patterns": [
            {
                "match": rf"(?<![A-Za-z0-9_])(_offset)[ \t]+({qual_ident})(\.)({ident})",
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type_name"]},
                    "3": {"name": SCOPE["dot"]},
                    "4": {"name": SCOPE["member"]},
                },
            },
            {
                "match": (
                    r"(?<![A-Za-z0-9_])(_obj|_cast|_size_of|_array|_tensor)"
                    rf"[ \t]+(int|float|ptr|handle|byte|bool)(?![A-Za-z0-9_])"
                ),
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type"]},
                },
            },
            {
                "match": (
                    r"(?<![A-Za-z0-9_])(_obj|_cast|_size_of|_array|_tensor)"
                    rf"[ \t]+({qual_ident})"
                ),
                "captures": {
                    "1": {"name": SCOPE["immediate"]},
                    "2": {"name": SCOPE["type_name"]},
                },
            },
        ]
    }

    # ---- labels -----------------------------------------------------------
    repo["labels"] = {
        "patterns": [
            {
                "match": rf"(?<![A-Za-z0-9_])({ident})(:)(?![A-Za-z0-9_:])",
                "captures": {
                    "1": {"name": SCOPE["function"]},
                    "2": {"name": SCOPE["label_colon"]},
                },
            }
        ]
    }

    # ---- stores / destructuring / increments -----------------------------
    repo["variables"] = {
        "patterns": [
            {
                "match": r"(?<![A-Za-z0-9_])_(?:!|#)(?![A-Za-z0-9_])",
                "name": SCOPE["wildcard"],
            },
            {
                "match": rf"(?<![A-Za-z0-9_])({ident})(#)([A-Za-z_][A-Za-z0-9_]*)?",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["destructure"]},
                    "3": {"name": SCOPE["member"]},
                },
            },
            {
                "match": rf"(?<![A-Za-z0-9_])({ident})(!)(?![A-Za-z0-9_])",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["assign"]},
                },
            },
            {
                "match": rf"(?<![A-Za-z0-9_])({ident})(\+\+|\+=)",
                "captures": {
                    "1": {"name": SCOPE["variable"]},
                    "2": {"name": SCOPE["assign"]},
                },
            },
        ]
    }

    repo["types"] = {
        "patterns": [
            {
                "match": r"(?<![A-Za-z0-9_])(?:int|float|ptr|handle|byte|bool)(?![A-Za-z0-9_])",
                "name": SCOPE["type"],
            }
        ]
    }
    repo["booleans"] = {
        "patterns": [
            {
                "match": r"(?<![A-Za-z0-9_])(?:true|false)(?![A-Za-z0-9_])",
                "name": SCOPE["bool"],
            }
        ]
    }
    repo["keywords"] = {
        "patterns": [
            {
                "match": word_pattern(immediate_words),
                "name": SCOPE["immediate"],
            },
            {
                "match": word_pattern(directive_words),
                "name": SCOPE["directive"],
            },
            {
                "match": word_pattern(control_words),
                "name": SCOPE["control"],
            },
            {
                "match": word_pattern(builtin_words),
                "name": SCOPE["builtin"],
            },
            *(
                [
                    {
                        "match": word_pattern(extension_words),
                        "name": SCOPE["extension_op"],
                    }
                ]
                if extension_words
                else []
            ),
        ]
    }

    repo["identifiers"] = {
        "patterns": [
            {
                # extension op: ext.op
                "match": rf"(?<![A-Za-z0-9_])({ident})(\.)({ident})",
                "captures": {
                    "1": {"name": SCOPE["namespace"]},
                    "2": {"name": SCOPE["dot"]},
                    "3": {"name": SCOPE["extension_op"]},
                },
            },
            {
                # qualified package name: alias:name
                "match": rf"(?<![A-Za-z0-9_])({ident})(:)({ident})",
                "captures": {
                    "1": {"name": SCOPE["namespace"]},
                    "2": {"name": SCOPE["colon"]},
                    "3": {"name": SCOPE["variable"]},
                },
            },
            {
                "match": rf"(?<![A-Za-z0-9_])({ident})(?![A-Za-z0-9_])",
                "name": SCOPE["variable"],
            },
        ]
    }

    repo["punctuation"] = {
        "patterns": [
            {"match": r"\[", "name": SCOPE["bracket_begin"]},
            {"match": r"\]", "name": SCOPE["bracket_end"]},
            {"match": r"\{", "name": SCOPE["brace_begin"]},
            {"match": r"\}", "name": SCOPE["brace_end"]},
            {"match": r"\(", "name": SCOPE["paren_begin"]},
            {"match": r"\)", "name": SCOPE["paren_end"]},
            {"match": r",", "name": SCOPE["comma"]},
            {"match": r"\.", "name": SCOPE["dot"]},
            {"match": r":", "name": SCOPE["anon"]},
        ]
    }

    return {
        "$schema": "https://raw.githubusercontent.com/martinring/tmlanguage/master/tmLanguage.json",
        "name": "Nmerkar",
        "scopeName": "source.nmerkar",
        "fileTypes": ["n", "nd"],
        "patterns": [
            {"include": "#comments"},
            {"include": "#strings"},
            {"include": "#dense-delimiters"},
            {"include": "#directives"},
            {"include": "#dense-tags"},
            {"include": "#dense-call"},
            {"include": "#dense-vspace"},
            {"include": "#dense-numbers"},
            {"include": "#numbers"},
            {"include": "#dense-type-glyphs"},
            {"include": "#dense-op-glyphs"},
            {"include": "#dense-syntax-glyphs"},
            {"include": "#calls"},
            {"include": "#immediates"},
            {"include": "#labels"},
            {"include": "#variables"},
            {"include": "#types"},
            {"include": "#booleans"},
            {"include": "#keywords"},
            {"include": "#identifiers"},
            {"include": "#punctuation"},
        ],
        "repository": repo,
    }


def build_ext_data(data, extension_ops: set[str]) -> dict:
    """Runtime data used by the extension's semantic label provider."""
    live = data["live"]
    all_word_ops = {mn for _, _, mn, _ in live if mn != "'"}
    call_glyph = next(chr(cp) for _, _, mn, cp in live if mn == "'")
    setv_glyph = next(chr(cp) for _, name, _, cp in live if name == "SETV")
    ret_glyph = next(chr(cp) for _, name, _, cp in live if name == "RET")
    reserved = sorted(
        all_word_ops
        | {
            "_array",
            "_tensor",
            "int",
            "float",
            "ptr",
            "handle",
            "byte",
            "bool",
            "true",
            "false",
        }
    )
    return {
        "extensionOps": sorted(extension_ops),
        "reserved": reserved,
        "glyphs": {
            "labelDef": data["syntax"]["label_def"],
            "anonDef": data["syntax"]["anon_def"],
            "method": data["syntax"]["method"],
            "call": call_glyph,
            "setv": setv_glyph,
            "ret": ret_glyph,
        },
        "vSpace": list(data["v_space"]),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true", help="fail if the checked-in grammar is stale")
    args = ap.parse_args()

    data = load_lex()
    extension_ops = load_extension_ops()
    grammar = build_grammar(data, extension_ops)
    text = json.dumps(grammar, ensure_ascii=False, indent=2) + "\n"
    ext_data = build_ext_data(data, extension_ops)
    data_text = json.dumps(ext_data, ensure_ascii=False, indent=2) + "\n"

    if args.check:
        stale = []
        for path, expected in ((OUT_JSON, text), (OUT_DATA, data_text)):
            if not path.exists() or path.read_text() != expected:
                stale.append(str(path))
        if stale:
            print(
                f"stale: {', '.join(stale)}; run {Path(__file__)}",
                file=sys.stderr,
            )
            return 1
        print(f"{OUT_JSON} and {OUT_DATA} are up to date")
        return 0

    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)
    OUT_JSON.write_text(text)
    OUT_DATA.write_text(data_text)
    print(f"wrote {OUT_JSON} and {OUT_DATA}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
