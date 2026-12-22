#!/usr/bin/env python3
"""IR + runtime checks for outline / func-outline (LLVM 21)."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: outline(prob=100,min_insts=4,max_outlines=4)")))
int outlined_mix(int x, int y) {
    int a = x * 3 + 7;
    int b = y ^ 0x5a;
    if (a > b) {
        int c = a + b * 2;
        c ^= (a << 1);
        c += 11;
        c ^= (b >> 1);
        return c;
    }
    int d = b - a;
    d *= 5;
    d ^= 19;
    d += (a & 31);
    return d + 3;
}

__attribute__((noinline))
int plain_mix(int x, int y) {
    return outlined_mix(x, y);
}

int main(void) {
    int acc = 0;
    acc += outlined_mix(17, 4);
    acc += outlined_mix(2, 19);
    acc += plain_mix(8, 8);
    printf("%d\n", acc);
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int outlined_default(int x, int y) {
    int a = x * 5 + 9;
    int b = y + 13;
    if ((a ^ b) & 1) {
        int c = a + b * 3;
        c ^= 21;
        c += (a << 2);
        return c;
    }
    int d = b * 7 - a;
    d ^= 0x33;
    d += 5;
    return d;
}
int main(void) {
    printf("%d\n", outlined_default(11, 6) + outlined_default(3, 20));
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def compile_ir(clang, src: Path, ll: Path, extra=None):
    cmd = [clang, "-S", "-emit-llvm", "-O0", str(src), "-o", str(ll)]
    if extra:
        cmd[1:1] = extra
    run(cmd)


def obfuscate(opt, plugin, ll: Path, out: Path, extra_flags):
    cmd = [
        opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
        "-obf-seed=1", "-obf-deterministic", "-obf-verify",
        "-S", str(ll), "-o", str(out),
    ] + extra_flags
    return run(cmd)


def verify_ir(opt, ll: Path):
    run([opt, "-passes=verify", "-disable-output", str(ll)])


def find_fn_body(ir: str, name: str) -> str:
    idx = 0
    while True:
        d = ir.find("define ", idx)
        if d < 0:
            raise AssertionError(f"missing define for {name}")
        line_end = ir.find("\n", d)
        header = ir[d:line_end]
        if f"@{name}(" in header:
            end = ir.find("\n}", d)
            return ir[d:end + 2]
        idx = line_end + 1


def assert_outlined(ir: str, name: str):
    if ".obf.out." not in ir:
        raise AssertionError("outline did not create any .obf.out. helpers")
    body = find_fn_body(ir, name)
    if ".obf.out." not in body and "call" not in body:
        raise AssertionError(f"{name} does not call an outlined helper:\n{body}")
    if "internal" not in ir or "noinline" not in ir:
        raise AssertionError("outlined helpers missing internal/noinline")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()

    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="func-outline-") as td:
        root = Path(td)
        csrc = root / "outline.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "outline.ll"
        compile_ir(args.clang, csrc, ll)

        obf_ll = root / "outline.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        assert_outlined(ir, "outlined_mix")
        verify_ir(args.opt, obf_ll)
        if ".obf.out." in find_fn_body(ir, "plain_mix"):
            raise AssertionError("unannotated function was outlined")

        for optlvl in ("-O0", "-O2"):
            exe = root / f"outline{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        dbg_ll = root / "outline.g.ll"
        compile_ir(args.clang, csrc, dbg_ll, extra=["-g"])
        dbg_obf = root / "outline.g.obf.ll"
        obfuscate(args.opt, plugin, dbg_ll, dbg_obf, [])
        verify_ir(args.opt, dbg_obf)
        run([args.clang, "-O0", "-g", str(dbg_obf), "-o", str(root / "outline.g0")])
        run([args.clang, "-O2", "-g", str(dbg_obf), "-o", str(root / "outline.g2")])

        warn_ll = root / "outline.warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=outline(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "outline" not in warn:
            raise AssertionError("outline unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=outline"])
        default_ir = default_obf.read_text()
        if ".obf.out." not in default_ir:
            raise AssertionError("-obf-default=outline did not create helpers")
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError("-obf-default=outline changed runtime output")

        alias_obf = root / "alias.obf.ll"
        obfuscate(args.opt, plugin, ll, alias_obf,
                  ["-obf-default=func-outline(prob=100,min_insts=4)"])
        if ".obf.out." not in alias_obf.read_text():
            raise AssertionError("func-outline alias did not create helpers")

    print("func outline tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
