#!/usr/bin/env python3
"""IR + runtime checks for cmpobf / cmp-obf / cmp (LLVM 21)."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>
#include <stdint.h>
#include <limits.h>

__attribute__((noinline, annotate("obf: cmpobf(prob=100,level=2)")))
int cmp_all(int a, int b) {
    int acc = 0;
    acc += (a == b);
    acc += (a != b) * 2;
    acc += (a < b) * 3;
    acc += (a <= b) * 4;
    acc += (a > b) * 5;
    acc += (a >= b) * 6;
    unsigned ua = (unsigned)a;
    unsigned ub = (unsigned)b;
    acc += (ua < ub) * 7;
    acc += (ua <= ub) * 8;
    acc += (ua > ub) * 9;
    acc += (ua >= ub) * 10;
    return acc;
}

__attribute__((noinline, annotate("obf: cmp-obf(prob=100,level=3)")))
int cmp_bounds(void) {
    int vals[] = { INT32_MIN, INT32_MAX, 0, -1, 1, 42, -42 };
    unsigned uvals[] = { 0u, 1u, UINT32_MAX, 0x80000000u, 42u };
    int acc = 0;
    for (unsigned i = 0; i < sizeof(vals)/sizeof(vals[0]); ++i) {
        for (unsigned j = 0; j < sizeof(vals)/sizeof(vals[0]); ++j) {
            acc += cmp_all(vals[i], vals[j]);
        }
    }
    for (unsigned i = 0; i < sizeof(uvals)/sizeof(uvals[0]); ++i) {
        for (unsigned j = 0; j < sizeof(uvals)/sizeof(uvals[0]); ++j) {
            unsigned a = uvals[i], b = uvals[j];
            acc += (a == b) + (a != b) + (a < b) + (a <= b) + (a > b) + (a >= b);
        }
    }
    int8_t c = -128, d = 127;
    acc += (c < d) + (c == d) + ((uint8_t)c > (uint8_t)d);
    int64_t x = INT64_MIN, y = INT64_MAX;
    acc += (x < y) + (x != y) + ((uint64_t)x > (uint64_t)y);
    return acc;
}

int main(void) {
    printf("%d\n", cmp_bounds() + cmp_all(INT32_MIN, INT32_MAX) +
           cmp_all(-1, 0) + cmp_all(0, -1));
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int cmp_default(int a, int b) {
    return (a < b) + (a == b) * 3 + ((unsigned)a > (unsigned)b);
}
int main(void) {
    printf("%d\n", cmp_default(-5, 9) + cmp_default(3, 3));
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

    with tempfile.TemporaryDirectory(prefix="cmp-obf-") as td:
        root = Path(td)
        csrc = root / "cmp.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "cmp.ll"
        compile_ir(args.clang, csrc, ll)
        obf_ll = root / "cmp.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        body = find_fn_body(ir, "cmp_all")
        if "cmpobf." not in body and "mba." not in body:
            raise AssertionError("cmpobf did not rewrite comparisons:\n" + body)
        verify_ir(args.opt, obf_ll)

        for optlvl in ("-O0", "-O2"):
            exe = root / f"cmp{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        warn_ll = root / "warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=cmp(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "cmpobf" not in warn:
            raise AssertionError("cmpobf unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=cmpobf"])
        default_ir = default_obf.read_text()
        if "cmpobf." not in default_ir and "mba." not in default_ir:
            raise AssertionError("-obf-default=cmpobf did not rewrite compares")
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError("-obf-default=cmpobf changed runtime")

        alias_obf = root / "alias.obf.ll"
        obfuscate(args.opt, plugin, ll, alias_obf,
                  ["-obf-default=cmp-obf(prob=100,level=1)"])
        if "cmpobf." not in alias_obf.read_text() and "mba." not in alias_obf.read_text():
            raise AssertionError("cmp-obf alias did not rewrite comparisons")

    print("cmp-obf tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
