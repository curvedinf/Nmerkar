#!/bin/sh
# Build the web layer in place:
#   1. cargo build the compiler for wasm32-unknown-unknown (nk.wasm)
#   2. inline it (base64) into web/nk.wrapper.js  -> web/nk.js
#   3. bake the example sources into web/example.template.html
#                                        -> web/example.html
#
# The built files are the deliverable: web/example.html + web/nk.js work
# from file:// (the selector lists the repo's existing example programs,
# baked in at build time). web/nk.wrapper.js and web/example.template.html
# are the build inputs (templates with placeholders).
set -e
cd "$(dirname "$0")/.."

# --lib: the cdylib is the artifact (nk.wasm). Building the bin too collides
# with the lib's output filename on this target.
cargo build --release --lib --target wasm32-unknown-unknown --manifest-path comp/Cargo.toml

python3 - <<'PY'
import base64, json, pathlib
from pathlib import Path

root = pathlib.Path(".")
wasm = root / "comp" / "target" / "wasm32-unknown-unknown" / "release" / "nk.wasm"

# Do not disclose the builder's home or scratch paths in the committed WASM.
# Rust's precompiled standard library embeds absolute source paths in its data
# section.  Replace only same-length byte sequences in that section; code,
# section sizes and the C ABI remain untouched.  Fail rather than silently
# shipping a path that the sanitizer did not recognize.
def read_varuint(buf, at):
    value = 0
    shift = 0
    while True:
        byte = buf[at]
        at += 1
        value |= (byte & 0x7f) << shift
        if not byte & 0x80:
            return value, at
        shift += 7

def placeholder(length):
    base = b"NKBUILD"
    return (base + b"x" * length)[:length] if length >= len(base) else b"x" * length

def redact_builder_paths(data):
    prefixes = {str(root.resolve()).encode(), str(Path.home()).encode()}
    scratch = Path("/tmp/opencode")
    if scratch.exists():
        prefixes.add(str(scratch).encode())
    prefixes = sorted((p for p in prefixes if p), key=len, reverse=True)
    out = bytearray(data)
    at = 8
    while at < len(out):
        section = out[at]
        at += 1
        size, at = read_varuint(out, at)
        start = at
        end = start + size
        if end > len(out):
            raise SystemExit("web build: truncated WASM section")
        if section == 11:  # data section; never rewrite executable code
            payload = bytes(out[start:end])
            for prefix in prefixes:
                payload = payload.replace(prefix, placeholder(len(prefix)))
            out[start:end] = payload
        at = end
    for prefix in prefixes:
        if prefix in out:
            raise SystemExit("web build: unsanitized builder path in WASM")
    return bytes(out)

b64 = base64.b64encode(redact_builder_paths(wasm.read_bytes())).decode("ascii")

nk = (root / "web" / "nk.wrapper.js").read_text().replace("__WASM_B64__", b64)
(root / "web" / "nk.js").write_text(nk)

# The selector's sample set: existing repo programs that run in the browser
# (no shell, no file I/O, no wall-clock, no infinite loops). shelltest needs
# node's child_process; text/chat runs forever; examples/gnu needs file I/O.
SAMPLES = [
    "examples/hello.n",
    "examples/fib.n",
    "examples/dot.n",
    "examples/maptest.n",
    "examples/matmul.n",
    "examples/memtest.n",
    "examples/ring.n",
    "examples/strtest.n",
    "examples/weave.n",
    "examples/text/matmul.n",
]
samples = {}
for p in SAMPLES:
    samples[p[: -len(".n")]] = (root / p).read_text()
payload = json.dumps(samples).replace("</", "<\\/")
page = (root / "web" / "example.template.html").read_text()
page = page.replace("__EX_SAMPLES__", payload)
(root / "web" / "example.html").write_text(page)
print("wrote", root / "web" / "nk.js", "and", root / "web" / "example.html")
PY
