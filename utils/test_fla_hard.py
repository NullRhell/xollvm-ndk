#!/usr/bin/env python3
"""IR + runtime checks for hardened flattening (LLVM 21)."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: fla(level=2,dispatchers=3,mba_state=1)")))
int flat_mix(int x, int y) {
    int a = x * 3 + 7;
    int b = y ^ 0x5a;
    int acc = 0;
    for (int i = 0; i < 6; ++i) {
        if ((a + i) > b)
            acc += a ^ (b + i);
        else
            acc -= b - (a ^ i);
        if (acc & 1)
            acc += 11;
        else
            acc ^= 19;
    }
    return acc + a - b;
}

int main(void) {
    printf("%d\n", flat_mix(17, 4) + flat_mix(2, 19) + flat_mix(-3, 8));
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int flat_default(int x) {
    int a = x * 5 + 1;
    if (a & 1)
        return a + 9;
    return a ^ 21;
}
int main(void) {
    printf("%d\n", flat_default(8) + flat_default(3));
    return 0;
}
"""

CLASSIC_SRC = r"""
#include <stdio.h>
__attribute__((noinline, annotate("obf: flattening")))
int flat_classic(int x, int y) {
    int a = x + y * 2;
    if (a > 10)
        return a - 3;
    if (a < 0)
        return a + 7;
    return a ^ 5;
}
int main(void) {
    printf("%d\n", flat_classic(4, 5) + flat_classic(-2, 1));
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def compile_ir(clang, src: Path, ll: Path):
    run([clang, "-S", "-emit-llvm", "-O0", str(src), "-o", str(ll)])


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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())

    with tempfile.TemporaryDirectory(prefix="fla-hard-") as td:
        root = Path(td)
        csrc = root / "fla.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "fla.ll"
        compile_ir(args.clang, csrc, ll)
        obf_ll = root / "fla.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        body = find_fn_body(ir, "flat_mix")
        disps = set(re.findall(r"fla\.dispatch\.\d+", body + ir))
        if len(disps) < 2:
            raise AssertionError(f"expected multiple dispatchers, got {disps}")
        if "mba." not in body and "xor" not in body:
            raise AssertionError("mba_state=1 did not emit MBA state updates")
        verify_ir(args.opt, obf_ll)

        for optlvl in ("-O0", "-O2"):
            exe = root / f"fla{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        warn_ll = root / "warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=fla(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "flattening" not in warn:
            raise AssertionError("fla unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=fla(level=2)"])
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError("-obf-default=fla(level=2) changed runtime")

        classic_src = root / "classic.c"
        classic_src.write_text(CLASSIC_SRC)
        classic_ll = root / "classic.ll"
        compile_ir(args.clang, classic_src, classic_ll)
        classic_base = root / "classic.base"
        run([args.clang, "-O0", str(classic_src), "-o", str(classic_base)])
        classic_out = run([str(classic_base)]).stdout
        classic_obf = root / "classic.obf.ll"
        obfuscate(args.opt, plugin, classic_ll, classic_obf, [])
        verify_ir(args.opt, classic_obf)
        classic_exe = root / "classic"
        run([args.clang, "-O0", str(classic_obf), "-o", str(classic_exe)])
        if run([str(classic_exe)]).stdout != classic_out:
            raise AssertionError("bare flattening changed runtime")

    print("hardened flattening tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
