#!/usr/bin/env python3
"""Combo + aarch64-linux-android24 checks for the new obfuscation features."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static const uint32_t kSboxish[8] = {
    0xA1B2C3D4u, 0x10203040u, 0x55667788u, 0x99AABBCCu,
    0x0F1E2D3Cu, 0xAABBCCDDu, 0x13579BDFu, 0x2468ACE0u
};

__attribute__((noinline, annotate(
    "obf: strenc(mode=stack,zeroize=1),fla(level=2),cmpobf,rodatasplit,"
    "varsplit,outline,bogusfuncs,icall,stub")))
int combo_mix(int x, int y) {
    const char *tag = "combo-secret-tag";
    int acc = x + (int)strlen(tag);
    for (int i = 0; i < 8; ++i) {
        acc ^= (int)kSboxish[i];
        if (acc < y)
            acc += y - x;
        else if (acc == y)
            acc ^= 0x33;
        else
            acc -= (x ^ i);
    }
    return acc + tag[0];
}

int main(void) {
    printf("%d\n", combo_mix(11, 4) + combo_mix(-2, 9));
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())

    with tempfile.TemporaryDirectory(prefix="obf-combo-") as td:
        root = Path(td)
        csrc = root / "combo.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "combo.ll"
        run([args.clang, "-S", "-emit-llvm", "-O0", str(csrc), "-o", str(ll)])
        obf_ll = root / "combo.obf.ll"
        run([
            args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
            "-obf-seed=1", "-obf-deterministic", "-obf-verify",
            "-S", str(ll), "-o", str(obf_ll),
        ])
        ir = obf_ll.read_text()
        if "combo-secret-tag" in ir:
            raise AssertionError("combo left a plaintext stack string")
        run([args.opt, "-passes=verify", "-disable-output", str(obf_ll)])

        for optlvl in ("-O0", "-O2"):
            exe = root / f"combo{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"combo runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        obj = root / "combo.aarch64.o"
        run([
            args.clang, "-target", "aarch64-linux-android24",
            "-c", str(obf_ll), "-o", str(obj),
        ])
        if not obj.exists() or obj.stat().st_size == 0:
            raise AssertionError("aarch64-linux-android24 cross-compile produced no object")

    print("combo + aarch64 tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
