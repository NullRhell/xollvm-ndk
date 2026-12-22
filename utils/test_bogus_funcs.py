#!/usr/bin/env python3
"""IR + runtime checks for bogusfuncs / bogus-funcs (LLVM 21)."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: bogusfuncs(count=3,prob=100)")))
int decoyed_mix(int x, int y) {
    int a = x * 9 + 1;
    int b = y ^ 0x3c;
    if (a > b)
        return a + b * 2 + 5;
    return b - a + 17;
}

__attribute__((noinline))
int plain_mix(int x, int y) {
    return x + y + 4;
}

int main(void) {
    int acc = decoyed_mix(12, 3) + decoyed_mix(1, 20) + plain_mix(4, 5);
    printf("%d\n", acc);
    return 0;
}
"""

COMBO_SRC = r"""
#include <stdio.h>

__attribute__((visibility("default"), noinline,
               annotate("obf: stub, outline, bogusfuncs, icall, mba")))
int exported_mix(int x, int y) {
    int a = x * 4 + 6;
    int b = y ^ 0x21;
    if (a >= b) {
        int c = a + b * 3;
        c ^= (a << 1);
        c += 9;
        return c;
    }
    int d = b - a;
    d *= 3;
    d ^= 11;
    d += 4;
    return d;
}

int main(void) {
    printf("%d\n", exported_mix(14, 5) + exported_mix(2, 18));
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int decoyed_default(int x) {
    int a = x * 7 + 2;
    if (a & 1)
        return a + 13;
    return a ^ 29;
}
int main(void) {
    printf("%d\n", decoyed_default(8) + decoyed_default(3));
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


def assert_decoys(ir: str, name: str):
    if ".obf.aux." not in ir:
        raise AssertionError("bogusfuncs did not create any .obf.aux. decoys")
    body = find_fn_body(ir, name)
    if "obf.aux.pred" not in body and "obf.aux.dead" not in body:
        raise AssertionError(f"{name} is missing the opaque dead-branch anchor:\n{body}")
    if "load volatile" not in body:
        raise AssertionError(f"{name} is missing the volatile guard load:\n{body}")
    if ".obf.aux." not in body:
        raise AssertionError(f"{name} does not reference a decoy:\n{body}")
    if "internal" not in ir or "noinline" not in ir:
        raise AssertionError("decoy functions missing internal/noinline")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()

    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="bogus-funcs-") as td:
        root = Path(td)
        csrc = root / "bogus.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "bogus.ll"
        compile_ir(args.clang, csrc, ll)

        obf_ll = root / "bogus.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        assert_decoys(ir, "decoyed_mix")
        verify_ir(args.opt, obf_ll)
        if "obf.aux.pred" in find_fn_body(ir, "plain_mix"):
            raise AssertionError("unannotated function received decoy anchors")

        for optlvl in ("-O0", "-O2"):
            exe = root / f"bogus{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        gc_obj = root / "bogus.gc.o"
        run([
            args.clang, "-O2", "-c", str(obf_ll), "-o", str(gc_obj),
            "-ffunction-sections", "-fdata-sections",
        ])
        gc_exe = root / "bogus.gc"
        run([
            args.clang, "-O2", str(obf_ll), "-o", str(gc_exe),
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        ])
        if run([str(gc_exe)]).stdout != base_out:
            raise AssertionError("gc-sections runtime mismatch")
        nm = run(["llvm-nm-21", "--defined-only", str(gc_exe)]).stdout
        if ".obf.aux." not in nm:
            raise AssertionError("gc-sections stripped anchored decoy functions")

        dbg_ll = root / "bogus.g.ll"
        compile_ir(args.clang, csrc, dbg_ll, extra=["-g"])
        dbg_obf = root / "bogus.g.obf.ll"
        obfuscate(args.opt, plugin, dbg_ll, dbg_obf, [])
        verify_ir(args.opt, dbg_obf)

        warn_ll = root / "bogus.warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=bogusfuncs(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "bogusfuncs" not in warn:
            raise AssertionError(
                "bogusfuncs unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=outline,bogusfuncs"])
        default_ir = default_obf.read_text()
        if ".obf.aux." not in default_ir:
            raise AssertionError("-obf-default=outline,bogusfuncs missed decoys")
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError(
                "-obf-default=outline,bogusfuncs changed runtime output")

        combo_src = root / "combo.c"
        combo_src.write_text(COMBO_SRC)
        combo_base = root / "combo.base"
        run([args.clang, "-O0", str(combo_src), "-o", str(combo_base)])
        combo_out = run([str(combo_base)]).stdout
        combo_ll = root / "combo.ll"
        compile_ir(args.clang, combo_src, combo_ll)
        combo_obf = root / "combo.obf.ll"
        obfuscate(args.opt, plugin, combo_ll, combo_obf, [])
        combo_ir = combo_obf.read_text()
        if ".obf.impl." not in combo_ir:
            raise AssertionError("combo stub did not extract .obf.impl.")
        if ".obf.out." not in combo_ir:
            raise AssertionError("combo outline did not create .obf.out.")
        if ".obf.aux." not in combo_ir:
            raise AssertionError("combo bogusfuncs did not create .obf.aux.")
        verify_ir(args.opt, combo_obf)
        for optlvl in ("-O0", "-O2"):
            exe = root / f"combo{optlvl}"
            run([args.clang, optlvl, str(combo_obf), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != combo_out:
                raise AssertionError(
                    f"combo runtime mismatch at {optlvl}: {got!r} vs {combo_out!r}")

        aa_src = root / "combo.aa.c"
        aa_src.write_text(r"""
__attribute__((visibility("default"), noinline,
               annotate("obf: stub, outline, bogusfuncs, icall, mba")))
int exported_mix(int x, int y) {
    int a = x * 4 + 6;
    int b = y ^ 0x21;
    if (a >= b) {
        int c = a + b * 3;
        c ^= (a << 1);
        c += 9;
        return c;
    }
    int d = b - a;
    d *= 3;
    d ^= 11;
    d += 4;
    return d;
}
""")
        aa_ll = root / "combo.aa.ll"
        run([
            args.clang, "--target=aarch64-linux-android24", "-ffreestanding",
            "-fno-stack-protector", "-S", "-emit-llvm", "-O0",
            str(aa_src), "-o", str(aa_ll),
        ])
        aa_obf = root / "combo.aa.obf.ll"
        obfuscate(args.opt, plugin, aa_ll, aa_obf, [])
        verify_ir(args.opt, aa_obf)
        aa_obj = root / "combo.aa.o"
        run([
            args.clang, "--target=aarch64-linux-android24", "-ffreestanding",
            "-fno-stack-protector", "-O2", "-c",
            str(aa_obf), "-o", str(aa_obj),
        ])
        if not aa_obj.is_file() or aa_obj.stat().st_size == 0:
            raise AssertionError("AArch64 Android object compilation failed")

        alias_obf = root / "alias.obf.ll"
        obfuscate(args.opt, plugin, ll, alias_obf,
                  ["-obf-default=bogus-funcs(count=2,prob=100)"])
        if ".obf.aux." not in alias_obf.read_text():
            raise AssertionError("bogus-funcs alias did not create decoys")

    print("bogus funcs tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
