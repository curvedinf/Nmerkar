"""Compile and run Nmerkar on the current Unix host, including generated C.

Usage: python3 qc/unix.py /path/to/nk /path/to/nks [--quick]
Run from any directory. --quick excludes the large compute and thread cases.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
COMP = ROOT / "comp"
NK = Path(sys.argv[1]).resolve()
NKS = Path(sys.argv[2]).resolve()
QUICK = "--quick" in sys.argv[3:]


def run(*args, cwd=COMP, ok=True, timeout=180):
    print("+", *map(str, args), flush=True)
    p = subprocess.run(args, cwd=cwd, text=True, capture_output=True, timeout=timeout)
    if (p.returncode == 0) != ok:
        raise AssertionError(
            f"exit={p.returncode}, expected {'success' if ok else 'failure'}\n"
            f"stdout:\n{p.stdout[-4000:]}\nstderr:\n{p.stderr[-4000:]}"
        )
    return p


def main():
    assert NK.is_file() and NKS.is_file(), "both nk and nks must be installed"
    run("cc", "--version")
    hello = run(NK, "--device", "cpu", '"unix smoke" print')
    assert "unix smoke" in hello.stdout, hello.stdout

    json_cases = '''
"[true,false,null,1,0]" parse_json values!
values to_json print
values 0 get type_of print
values 1 get type_of print
values 2 get type_of print
values 3 get type_of print
values 0 get 1 structural_equal print
values 0 get 1 eq print
values 0 get 2 add print
2 _cast byte to_json print
values unique to_json print
"{\\"flag\\":true,\\"empty\\":null}" parse_json record!
record "flag" get to_json print
record "empty" get to_json print
true type_of print
true 1 structural_equal print
false 0 structural_equal print
true 1 eq print
"false" bool cast to_json print
2 _cast bool to_json print
0 bool cast to_json print
[true false 1 0] to_json print
[true false] bool array flags!
flags to_json print
flags 0 get type_of print
flags 1 true set to_json print
flags to_json print
{true "bool" 1 "number"} mapping!
mapping true get print
mapping 1 get print
2 _cast byte print
'''
    json_result = run(NK, "--device", "cpu", json_cases)
    assert json_result.stdout.splitlines() == [
        '[true,false,null,1,0]', '21', '21', '2', '0',
        '0', '1', '3', '2', '[true,false,null,1,0]', 'true', 'null',
        '21', '0', '0', '1', 'false', 'true', 'false', '[true,false,1,0]',
        '[true,false]', '21', 'true', '[true,true]', 'bool', 'number', '2',
    ], json_result.stdout

    with tempfile.TemporaryDirectory(prefix="nk-qc-") as tmp:
        binary = Path(tmp) / "program"
        run(NK, "--device", "cpu", "-c", '"compiled" print', "-o", binary)
        assert "compiled" in run(binary).stdout
        run(NK, "--emit-c", '"c" print', "-o", Path(tmp) / "source")
        assert (Path(tmp) / "source.c").is_file()
        file = Path(tmp) / "main.n"
        file.write_text('"source file" print\n')
        assert "source file" in run(NK, "--device", "cpu", file).stdout
        boolean = Path(tmp) / "boolean.n"
        boolean.write_text("true to_json print\nfalse type_of print\n")
        run(NK, "--to-dense", boolean)
        dense = boolean.with_suffix(".nd")
        assert run(NK, "--device", "cpu", dense).stdout.splitlines() == ["true", "21"]
        text = Path(tmp) / "boolean-roundtrip.n"
        run(NK, "--to-text", dense, "-o", text)
        assert run(NK, "--device", "cpu", text).stdout.splitlines() == ["true", "21"]

    run(NKS, "--caps")
    run(NKS, "--policy", "pure", '"/etc/passwd" read_file print', ok=False)

    # every integration gate (t10/t11 were retired long ago). The heavy
    # compute cases (13-16) join the full run only.
    cases = [n for n in range(1, 40) if n not in (10, 11, 13, 14, 15, 16)]
    if not QUICK:
        cases += [13, 14, 15, 16]
    for number in cases:
        path, = (COMP / "tests").glob(f"t{number:02d}_*.n")
        args = [str(NK), "--device", "cpu"]
        if number == 13:
            args += ["--gc-threshold", "200000000"]
        # t19 is the one gate that must fail: a dying `check`
        # gates address fixtures relative to the repo root (t08 writes
        # tests/*.txt, t36 walks comp/tests/walktree) — same cwd as the
        # JS parity runner
        result = run(*args, path, cwd=ROOT, timeout=300, ok=(number != 19))
        if number == 15:
            assert result.stdout.split() == ["count:", "100000", "count2:", "25000"], result.stdout
        if number == 13:
            assert "139998" in result.stdout and "69999" in result.stdout
        if number == 14:
            assert "premium_sum:" in result.stdout and "sample[N-1]:" in result.stdout
        if number == 19:
            assert result.stderr == "nk: L5 [entry] check failed\n", result.stderr
    # extensions (SPEC "Extensions"), through the conformance fixtures: the
    # ops run on both paths of one binary; an op's capability is gated at
    # compile time like a core op's, and at run time by the ceiling
    ext_env = dict(os.environ, NKEXTPATH=str(COMP / "tests" / "exts"))
    x = subprocess.run([NK, "--device", "cpu", "-e", 'use "fixture"\n"Uryyb" rot13 print\n"Uryyb" fixture.rot13 print\ntick tick add print'],
                       cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert x.returncode == 0 and x.stdout.split() == ["Hello", "Hello", "3"], (x.returncode, x.stdout, x.stderr)
    g = subprocess.run([NKS, "--policy", "pure", "--allow", "ffi.use", "--device", "cpu", "-e", 'use "fixture"\n1 secret consume'],
                       cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert g.returncode == 1 and "sandbox: `secret` is disabled" in g.stderr, (g.returncode, g.stderr)
    ceil_env = dict(ext_env, NK_CAP_CEILING="")
    c = subprocess.run([NK, "--device", "cpu", "-e", 'use "fixture"\n1 secret consume'],
                       cwd=ROOT, text=True, capture_output=True, timeout=300, env=ceil_env)
    assert c.returncode == 1 and "cap denied: proc (runtime ceiling) in op_fixture_secret" in c.stderr, (c.returncode, c.stderr)
    # a fragment runs Nmerkar code: contained (a die is data, with its
    # message), on another thread, and through a declared callback convention
    CB = 'use "fixture"\n' + "dbl:\n  ret 5 5 add\n" + "dbl call0 print\n" + ": 1 0 div ret safe print print\nerr print\n" + ': "hey" ret spin print\n' + "0 acc!\n[1 2 3] : n! acc n add acc! ret each\nacc print\nret\n"
    k = subprocess.run([NK, "--device", "cpu", "-e", CB], cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert k.returncode == 0 and k.stdout.splitlines() == ["10", "0", "0", "DIV: division by zero", "hey", "6"], (k.returncode, k.stdout, k.stderr)
    # the host's own code, contained (uf_try_host): it returns with the stack
    # as it found it, and a die between a protection and its release leaves
    # no stale slot behind (the protect-depth delta is 0 on both paths)
    HD = 'use "fixture"\n' + "0 hostdie print print\n" + "1 hostdie print print\n" + "err print\nret\n"
    hd = subprocess.run([NK, "--device", "cpu", "-e", HD], cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert hd.returncode == 0 and hd.stdout.splitlines() == ["1", "0", "0", "0", "host died with a protection open"], (hd.returncode, hd.stdout, hd.stderr)
    a = subprocess.run([NK, "--device", "cpu", "-e", 'use "fixture"\n[1 2] h each\nret\nh: a! b!\n  ret 1'], cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert a.returncode == 1 and "declares 2 parameter(s) (a b) but the `each` callback provides only 1 value(s)" in a.stderr, (a.returncode, a.stderr)
    # a contained call with an argument and the label's frame: a helper with
    # locals that dies is data, and one that succeeds keeps its result
    SF = 'use "fixture"\n' + "dbl2:\n  n!\n  0 a!\n  n 2 mul a!\n  ret a\n" + "boom:\n  n!\n  n 0 div\n  ret n\n" + "5 dbl2 safe1 print print\n" + "5 boom safe1 print print\n" + "ret\n"
    sf = subprocess.run([NK, "--device", "cpu", "-e", SF], cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert sf.returncode == 0 and sf.stdout.splitlines() == ["1", "10", "0", "0"], (sf.returncode, sf.stdout, sf.stderr)
    # push-source-name: an anonymous expression before the op has no name
    an = subprocess.run([NK, "--device", "cpu", "-e", 'use "fixture"\n1 2 add tagged consume'], cwd=ROOT, text=True, capture_output=True, timeout=300, env=ext_env)
    assert an.returncode == 1 and "`tagged` needs a named value" in an.stderr, (an.returncode, an.stderr)

    # directory mode (README "nk somedir/"): the init thread publishes a
    # channel that main finds. main.n opens with a folded shared increment,
    # which shifts the init unit's entry point — a stale one let the thread
    # skip its first instructions with exit 0. Main's sleep fixes the order.
    d = run(NK, "--device", "cpu", "examples/dirtest", cwd=ROOT, timeout=300)
    assert d.stdout.splitlines() == ["84", "bg got: hello from main", "main done"], d.stdout
    print(f"PASS: {'quick' if QUICK else 'full'} Unix QC on {os.uname().sysname} {os.uname().machine}")


if __name__ == "__main__":
    main()
