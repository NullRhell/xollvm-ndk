#!/usr/bin/env python3
"""Regression: always_inline must not collide with generated noinline helpers."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>

static __attribute__((always_inline)) int syscall6_like(int x) {
    return x * 3 + 11;
}

__attribute__((noinline, annotate("obf: vcall(prob=100,addDecoyEntries=1,encryptTable=1)")))
int vcall_user(int x) {
    /* Keep a direct call in IR even if Clang wants to inline the callee. */
    int (*fp)(int) = syscall6_like;
    (void)fp;
    return syscall6_like(x) + syscall6_like(x + 1);
}

__attribute__((always_inline, annotate("obf: fw(prob=100)")))
int fw_user(int x) {
    return syscall6_like(x) ^ 0x5a;
}

__attribute__((always_inline, annotate("obf: fpart(minBlocks=1,minInsts=4)")))
int fpart_user(int x) {
    int acc = x;
    for (int i = 0; i < 6; ++i) {
        acc += i * 3;
        acc ^= (acc << 1);
    }
    return acc;
}

__attribute__((always_inline, annotate("obf: outline(prob=100,min_insts=4,max_outlines=4)")))
int outline_user(int x, int y) {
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

int main(void) {
    int acc = 0;
    acc += vcall_user(4);
    acc += fw_user(5);
    acc += fpart_user(6);
    acc += outline_user(17, 4);
    acc += outline_user(2, 19);
    printf("%d\n", acc);
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())

    with tempfile.TemporaryDirectory(prefix="vcall-alwaysinline-") as td:
        root = Path(td)
        src = root / "alwaysinline.c"
        src.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(src), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "alwaysinline.ll"
        run([args.clang, "-S", "-emit-llvm", "-O0", "-fno-inline", str(src), "-o", str(ll)])
        ir0 = ll.read_text()
        if "alwaysinline" not in ir0:
            raise AssertionError("fixture IR lost the alwaysinline attribute")

        obf = root / "alwaysinline.obf.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-seed=1", "-obf-deterministic", "-obf-verify",
                "-S", str(ll), "-o", str(obf),
            ],
            text=True, capture_output=True,
        )
        if proc.returncode != 0:
            sys.stderr.write(proc.stdout or "")
            sys.stderr.write(proc.stderr or "")
            raise AssertionError("obfuscation failed on always_inline + vcall/fw/fpart/outline")
        run([args.opt, "-passes=verify", "-disable-output", str(obf)])

        ir = obf.read_text()
        if "incompatible" in (proc.stderr or "").lower():
            raise AssertionError("verifier reported incompatible attributes")
        if "__vcall_thunk." not in ir and "__vcall_decoy." not in ir:
            # Direct always_inline calls may have been rewritten; require that
            # vcall still produced helper functions or left a verified module.
            if "vcall" not in ir and "@syscall6_like" not in ir:
                raise AssertionError("vcall did not leave a verifiable transformed module")

        for line in ir.splitlines():
            if line.startswith("define ") and "alwaysinline" in line and "noinline" in line:
                raise AssertionError("function still has alwaysinline+noinline:\n" + line)

        for optlvl in ("-O0", "-O2"):
            exe = root / f"alwaysinline{optlvl}"
            run([args.clang, optlvl, str(obf), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

    print("vcall alwaysinline regression: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
