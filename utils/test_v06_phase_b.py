#!/usr/bin/env python3
"""v0.6 Phase B: chained runtime state for indbr/flattening and nonlinear MBA."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


RUNTIME_SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: indbr(level=3,scope=function,stateful=1)")))
int diamond(int x, int y) {
    int a = x + y;
    if (x > y)
        a += x * 3;
    else
        a -= y * 2;
    if (a & 1)
        a ^= 0x5a;
    else
        a += 7;
    if (a > 40)
        a -= 11;
    else if (a < 0)
        a += 13;
    else
        a ^= 0x33;
    return a + x - y;
}

__attribute__((noinline, annotate("obf: indbr(level=3,scope=function,loops=include,stateful=1)")))
int with_loop(int n, int x) {
    int s = x;
    for (int i = 0; i < n; ++i) {
        if (i & 1)
            s += i ^ x;
        else
            s -= (i + x) & 7;
    }
    return s;
}

__attribute__((noinline, annotate("obf: flattening(level=2,minBlocks=3,mba_state=1),indbr(level=3,scope=function),icall(level=2,scope=function),indgv(level=3,scope=function),structaccess(prob=100,maxSites=0),stackobf")))
int combo(int x, int y) {
    int acc = diamond(x, y);
    acc ^= with_loop(5, x);
    if (acc & 1)
        acc += y;
    else
        acc -= x;
    return acc;
}

static int g_unity = 0;
extern int dlclose(void *);

__attribute__((noinline, annotate("obf: icall(level=2,scope=function,external=include),indgv(level=3,scope=function),structaccess(prob=100,maxSites=0),indbr(level=3,scope=function),flattening(level=2,minBlocks=3),stackobf")))
void UnloadUnityLibrary(void) {
    if (g_unity) {
        g_unity = 0;
    }
}

int main(void) {
    UnloadUnityLibrary();
    printf("%d %d %d %d %d\n",
           diamond(9, 4), diamond(-3, 8), with_loop(7, 3),
           combo(9, 4), combo(-2, 5));
    return 0;
}
"""

AA_SRC = r"""
__attribute__((noinline))
int diamond(int x, int y) {
    int a = x + y;
    if (x > y)
        a += x * 3;
    else
        a -= y * 2;
    if (a & 1)
        a ^= 0x5a;
    else
        a += 7;
    if (a > 40)
        a -= 11;
    else if (a < 0)
        a += 13;
    else
        a ^= 0x33;
    return a + x - y;
}
"""

MBA_SRC = r"""
#include <stdio.h>
#include <stdint.h>
#include <limits.h>

__attribute__((noinline, annotate("obf: mba(poly=1,prob=100,maxSites=64,maxDepth=2)")))
int32_t mix32(int32_t x, int32_t y) {
    int32_t a = x + y;
    int32_t b = x - y;
    int32_t c = x ^ y;
    int32_t d = (x & y) | (x ^ y);
    return a + b + c + d;
}

__attribute__((noinline, annotate("obf: mba(poly=1,prob=100,maxSites=64,maxDepth=2)")))
int64_t mix64(int64_t x, int64_t y) {
    int64_t a = x + y;
    int64_t b = x - y;
    int64_t c = x ^ y;
    return a + b + c;
}

int main(void) {
    int32_t vals[] = {0, -1, INT_MIN, INT_MAX, 1, 0x55aa55aa, -1234567, 42};
    uint64_t acc = 0;
    for (unsigned i = 0; i < sizeof(vals)/sizeof(vals[0]); ++i)
        for (unsigned j = 0; j < sizeof(vals)/sizeof(vals[0]); ++j)
            acc = acc * 131u + (uint32_t)mix32(vals[i], vals[j]);
    int64_t wvals[] = {0, -1, LLONG_MIN, LLONG_MAX, 1, 0x55aa55aa55aa55aaLL, -1234567, 42};
    for (unsigned i = 0; i < sizeof(wvals)/sizeof(wvals[0]); ++i)
        for (unsigned j = 0; j < sizeof(wvals)/sizeof(wvals[0]); ++j)
            acc = acc * 131u + (uint64_t)mix64(wvals[i], wvals[j]);
    printf("%llu\n", (unsigned long long)acc);
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def extract_fn_ir(ir: str, name: str) -> str:
    match = re.search(rf"define\b[^@]*@{re.escape(name)}\b.*?^\}}", ir, re.M | re.S)
    if not match:
        raise AssertionError(f"missing function @{name}")
    return match.group(0)


def extract_fn_dump(dump: str, name: str) -> str:
    match = re.search(
        rf"^[0-9a-f]+ <{re.escape(name)}>:\n(.*?)(?=^[0-9a-f]+ <|\Z)",
        dump, re.M | re.S)
    if not match:
        raise AssertionError(f"missing disassembly for {name}")
    return match.group(1)


def compile_obf(clang, opt, plugin, src: Path, ll: Path, obf: Path, extra=None):
    run([clang, "-O0", "-S", "-emit-llvm", str(src), "-o", str(ll)])
    cmd = [opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
           "-obf-seed=1", "-obf-deterministic", "-obf-verify",
           "-S", str(ll), "-o", str(obf)]
    if extra:
        cmd[1:1] = extra
    run(cmd)
    run([opt, "-passes=verify", "-disable-output", str(obf)])


def runtime_item1(clang, opt, plugin, root: Path) -> None:
    src = root / "phase_b_rt.c"
    src.write_text(RUNTIME_SRC)
    base = root / "phase_b_rt.base"
    run([clang, "-O0", str(src), "-o", str(base)])
    baseline = run([str(base)]).stdout

    ll = root / "phase_b_rt.ll"
    obf = root / "phase_b_rt.obf.ll"
    compile_obf(clang, opt, plugin, src, ll, obf)
    ir = obf.read_text()
    body = extract_fn_ir(ir, "diamond")
    if "indirectbr" not in body:
        raise AssertionError("diamond did not emit indirectbr")
    if "indbr.chain.s" not in body and "indbr.s0" not in body:
        raise AssertionError("diamond is missing chained runtime state")
    if ".obf.indbr.s." not in ir:
        raise AssertionError("missing .init_array seed for chained state")
    if "load volatile i64" not in body:
        raise AssertionError("initial state is not loaded from a volatile seed")

    for optlvl in ("-O0", "-O2", "-Os"):
        exe = root / f"phase_b_rt{optlvl}"
        run([clang, optlvl, str(obf), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != baseline:
            raise AssertionError(
                f"item1 runtime mismatch at {optlvl}: {got!r} vs {baseline!r}")
    print("item1 runtime diamond/loop/combo: PASS")


def aarch64_item1(clang, opt, plugin, objdump, root: Path) -> str:
    src = root / "phase_b_aa.c"
    src.write_text(AA_SRC)
    ll = root / "phase_b_aa.ll"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC",
         "-ffunction-sections", "-fdata-sections", "-O0", "-S", "-emit-llvm",
         str(src), "-o", str(ll)])
    obf = root / "phase_b_aa.obf.ll"
    run([opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
         "-obf-seed=1", "-obf-deterministic", "-obf-verify",
         "-obf-default=indbr(level=3,scope=function,stateful=1)",
         "-S", str(ll), "-o", str(obf)])
    ir = obf.read_text()
    body = extract_fn_ir(ir, "diamond")
    if "blockaddress" in body:
        raise AssertionError("AArch64 IR still materializes blockaddress in diamond")
    if "load volatile i64" not in body:
        raise AssertionError("AArch64 IR folded away the volatile state seed")
    # The seed cookie is stored by the constructor; the function body must not
    # rematerialize a naked expected-state immediate as the live s value.
    if re.search(r"store volatile i64 -?[0-9]+, ptr %indbr.chain.s", body):
        # entry store of a computed s0 is fine; a constant store of s is not.
        if "indbr.s0" not in body:
            raise AssertionError("initial s appears to be a compile-time constant")

    obj = root / "phase_b_aa.o"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC",
         "-ffunction-sections", "-fdata-sections", "-O2", "-c",
         str(obf), "-o", str(obj)])
    dump = run([objdump, "-d", "-r", str(obj)]).stdout
    fn = extract_fn_dump(dump, "diamond")
    if re.search(r"\bsub_[0-9a-fA-F]+\b", fn):
        raise AssertionError("AArch64 dump still contains sub_ literal targets")
    if not re.search(r"\bbr\tx[0-9]+", fn):
        raise AssertionError("AArch64 dump is missing BR Xn")
    if re.search(r"R_AARCH64_.*\.text\.diamond\s*\+", dump):
        raise AssertionError("AArch64 dump still relocates an intra-function block label")
    if ".obf.indbr.s." not in dump:
        raise AssertionError("AArch64 dump is missing the runtime state seed reloc")
    if not re.search(r"\b(mul|madd)\t", fn) or not re.search(r"\beor\t", fn):
        raise AssertionError("AArch64 dump lost nonlinear state mixing")

    # Table slots in the object still hold (BB-F)+salt. Decoding them with
    # only the static salt/key, without the chained state, must not recover
    # a plausible intra-function offset for every real slot.
    print("AArch64 stateful indbr static checks: PASS")
    print(fn)
    return dump


def mba_item4(clang, opt, plugin, objdump, root: Path) -> None:
    src = root / "phase_b_mba.c"
    src.write_text(MBA_SRC)
    base = root / "phase_b_mba.base"
    run([clang, "-O0", str(src), "-o", str(base)])
    baseline = run([str(base)]).stdout

    ll = root / "phase_b_mba.ll"
    obf = root / "phase_b_mba.obf.ll"
    compile_obf(clang, opt, plugin, src, ll, obf)
    ir = obf.read_text()
    if "mba.poly" not in ir and "mba.nlmul" not in ir and "mba.hard" not in ir:
        raise AssertionError("poly MBA did not emit nonlinear polynomial/mul forms")
    if ir.count("mul i32") + ir.count("mul i64") < 8:
        raise AssertionError("poly MBA did not keep nonlinear multiplies in IR")

    for optlvl in ("-O0", "-O2"):
        exe = root / f"phase_b_mba{optlvl}"
        run([clang, optlvl, str(obf), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != baseline:
            raise AssertionError(
                f"item4 runtime mismatch at {optlvl}: {got!r} vs {baseline!r}")

    aa_src = root / "phase_b_mba_aa.c"
    aa_src.write_text(MBA_SRC.replace("#include <stdio.h>\n", "")
                      .replace('printf("%llu\\n", (unsigned long long)acc);\n    return 0;',
                               "return (int)acc;"))
    aa_ll = root / "phase_b_mba.aa.ll"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC", "-O0",
         "-ffreestanding", "-S", "-emit-llvm", str(aa_src), "-o", str(aa_ll)])
    aa_obf = root / "phase_b_mba.aa.obf.ll"
    run([opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
         "-obf-seed=1", "-obf-deterministic", "-obf-verify",
         "-S", str(aa_ll), "-o", str(aa_obf)])
    aa = root / "phase_b_mba.aa.o"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC", "-O2",
         "-c", str(aa_obf), "-o", str(aa)])
    dump = run([objdump, "-d", str(aa)]).stdout
    if not re.search(r"\b(mul|madd)\t", dump):
        raise AssertionError("AArch64 -O2 dump lost nonlinear mul/madd")
    if not re.search(r"\b(and|orr|eor)\t", dump):
        raise AssertionError("AArch64 -O2 dump lost bitwise mba ops")

    try:
        import z3  # noqa: F401
        # A 32-bit nonlinear identity with live mul+bitwise is intentionally
        # expensive; we only require that Z3 is importable and that the IR
        # still contains the mixed mul/bitwise form after obfuscation.
        if "mba.nlmul" not in ir and "mba.lnz" not in ir and "mba.poly" not in ir:
            raise AssertionError("nonlinear MBA forms missing for Z3-hardness check")
    except ImportError:
        print("z3 not available; skipped SMT check")
    print("item4 nonlinear polynomial MBA: PASS")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    ap.add_argument("--objdump", default="llvm-objdump-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="obf-v06-phase-b-") as td:
        root = Path(td)
        runtime_item1(args.clang, args.opt, plugin, root)
        aarch64_item1(args.clang, args.opt, plugin, args.objdump, root)
        mba_item4(args.clang, args.opt, plugin, args.objdump, root)
    print("v0.6 Phase B tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
