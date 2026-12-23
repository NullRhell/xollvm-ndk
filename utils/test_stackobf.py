#!/usr/bin/env python3
"""IR + runtime checks for stackobf / stack-obf / stackframe (LLVM 21)."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>
#include <stdint.h>

struct Pair {
    int a;
    int b;
};

__attribute__((noinline, annotate(
    "obf: stackobf(prob=100,frame_size=4096,dynamic_shift=1,scatter=1,"
    "decoys=6,sp_perturb=0)")))
int stack_locals(int x, int y) {
    int local = x + y;
    int *p = &local;
    struct Pair s;
    s.a = *p * 3;
    s.b = y - x;
    *p = s.a + s.b;
    return *p ^ s.a;
}

__attribute__((noinline, annotate(
    "obf: stack-obf(prob=100,dynamic_shift=1,scatter=1,sp_perturb=1)")))
int stack_perturb(int n) {
    int acc = n;
    int *p = &acc;
    *p += 7;
    return *p * 2;
}

__attribute__((noinline))
static int rec(int n, int acc) {
    int slot = acc ^ n;
    if (n <= 1)
        return slot + acc;
    return rec(n - 1, slot + 3);
}

__attribute__((noinline, annotate(
    "obf: stackframe(prob=100,scatter=1,dynamic_shift=1)")))
int stack_recurse(int n) {
    int base = n * 2;
    return rec(n, base) + base;
}

__attribute__((noinline, annotate(
    "obf: stackobf,indbr(level=3,scope=function),icall(level=2,scope=function),"
    "indgv(level=3,scope=function),flattening(level=2,dispatchers=2,mba_state=1),"
    "mba,bcf,cmpobf,strenc(mode=stack,zeroize=1),vcall,fpart,outline")))
int stack_combo(int x, int y) {
    const char *tag = "stack-combo-tag";
    int acc = x + (int)tag[0];
    for (int i = 0; i < 6; ++i) {
        if (acc < y)
            acc += y - x + i;
        else if (acc == y)
            acc ^= 0x33;
        else
            acc -= (x ^ i);
    }
    return acc + y;
}

int main(void) {
    printf("%d %d %d %d\n",
           stack_locals(11, 4),
           stack_perturb(9),
           stack_recurse(6),
           stack_combo(8, 3));
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int stack_default(int a, int b) {
    int v = a - b;
    int *p = &v;
    return *p + a;
}
int main(void) {
    printf("%d\n", stack_default(9, 4) + stack_default(-2, 5));
    return 0;
}
"""

AA_SRC = r"""
__attribute__((noinline))
int stack_frame(int x, int y) {
    int local = x + y * 3;
    int *p = &local;
    *p ^= 0x5a;
    return *p + y;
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
    match = re.search(
        rf"define\b[^@]*@{re.escape(name)}\b.*?^\}}", ir, re.M | re.S)
    if not match:
        raise AssertionError(f"missing define for {name}")
    return match.group(0)


def expect_stackobf_ir(body: str, name: str) -> None:
    if "stackobf.arena" not in body:
        raise AssertionError(f"{name} is missing the stackobf arena:\n{body}")
    if "stackobf.dyn" not in body and "alloca i8, i64" not in body:
        raise AssertionError(f"{name} is missing the dynamic stack shift:\n{body}")


def host_runtime(clang, opt, plugin, root: Path) -> None:
    csrc = root / "stack.c"
    csrc.write_text(SRC)
    baseline = root / "baseline"
    run([clang, "-O0", str(csrc), "-o", str(baseline)])
    base_out = run([str(baseline)]).stdout

    ll = root / "stack.ll"
    compile_ir(clang, csrc, ll)
    obf_ll = root / "stack.obf.ll"
    obfuscate(opt, plugin, ll, obf_ll, [])
    ir = obf_ll.read_text()
    expect_stackobf_ir(find_fn_body(ir, "stack_locals"), "stack_locals")
    perturb = find_fn_body(ir, "stack_perturb")
    if "stackobf.arena" not in perturb:
        raise AssertionError("stack_perturb is missing the stackobf arena")
    if '"frame-pointer"="all"' not in ir:
        raise AssertionError("sp_perturb/dynamic_shift did not stamp frame-pointer")
    verify_ir(opt, obf_ll)

    for optlvl in ("-O0", "-O2", "-Os"):
        exe = root / f"stack{optlvl}"
        run([clang, optlvl, str(obf_ll), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != base_out:
            raise AssertionError(
                f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

    warn_ll = root / "warn.ll"
    proc = subprocess.run(
        [
            opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
            "-obf-default=stackobf(not_a_real_flag=1)",
            "-S", str(ll), "-o", str(warn_ll),
        ],
        check=True, text=True, capture_output=True,
    )
    warn = (proc.stderr or "") + (proc.stdout or "")
    if "unknown parameter" not in warn or "stackobf" not in warn:
        raise AssertionError("stackobf unknown-parameter warning missing:\n" + warn)

    default_src = root / "default.c"
    default_src.write_text(DEFAULT_SRC)
    default_ll = root / "default.ll"
    compile_ir(clang, default_src, default_ll)
    default_base = root / "default.base"
    run([clang, "-O0", str(default_src), "-o", str(default_base)])
    default_out = run([str(default_base)]).stdout
    default_obf = root / "default.obf.ll"
    obfuscate(opt, plugin, default_ll, default_obf, ["-obf-default=stackobf"])
    default_ir = default_obf.read_text()
    if "stackobf.arena" not in default_ir:
        raise AssertionError("-obf-default=stackobf did not emit the arena")
    verify_ir(opt, default_obf)
    default_exe = root / "default"
    run([clang, "-O2", str(default_obf), "-o", str(default_exe)])
    if run([str(default_exe)]).stdout != default_out:
        raise AssertionError("-obf-default=stackobf changed runtime")

    alias_obf = root / "alias.obf.ll"
    obfuscate(opt, plugin, ll, alias_obf,
              ["-obf-default=stack-obf(prob=100,sp_perturb=0)"])
    if "stackobf.arena" not in alias_obf.read_text():
        raise AssertionError("stack-obf alias did not emit the arena")
    print("host x86_64 stackobf checks: PASS")


def aarch64_checks(clang, opt, plugin, objdump, root: Path) -> str:
    src = root / "stack_aa.c"
    src.write_text(AA_SRC)
    ll = root / "stack_aa.ll"
    run([
        clang, "--target=aarch64-none-linux-android24", "-fPIC",
        "-ffunction-sections", "-fdata-sections", "-O0", "-S", "-emit-llvm",
        str(src), "-o", str(ll),
    ])
    obf = root / "stack_aa.obf.ll"
    obfuscate(opt, plugin, ll, obf, ["-obf-default=stackobf"])
    verify_ir(opt, obf)
    body = find_fn_body(obf.read_text(), "stack_frame")
    expect_stackobf_ir(body, "stack_frame")

    excerpts = []
    for optlvl, tag in (("-O0", "o0"), ("-O2", "o2")):
        obj = root / f"stack_aa.{tag}.o"
        run([
            clang, "--target=aarch64-none-linux-android24", "-fPIC",
            "-ffunction-sections", "-fdata-sections", optlvl, "-c",
            str(obf), "-o", str(obj),
        ])
        dump = run([
            objdump, "-d", f"--disassemble-symbols=stack_frame", str(obj),
        ]).stdout
        has_dyn = bool(
            re.search(r"sub\tsp, sp, x[0-9]+", dump)
            or re.search(r"mov\tsp, x[0-9]+", dump)
        )
        has_fp = "x29" in dump
        has_big = bool(re.search(r"#0x1000|#4096|lsl #12", dump))
        if not has_dyn:
            raise AssertionError(
                f"AArch64 {optlvl} is missing a dynamic SP adjustment:\n{dump}")
        if not has_fp:
            raise AssertionError(
                f"AArch64 {optlvl} is missing frame pointer x29:\n{dump}")
        if not has_big:
            raise AssertionError(
                f"AArch64 {optlvl} is missing a large frame offset:\n{dump}")
        print(f"AArch64 Android {optlvl} stackobf checks: PASS")
        print(dump)
        excerpts.append(dump)
    return excerpts[-1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    ap.add_argument("--objdump", default="llvm-objdump-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())

    with tempfile.TemporaryDirectory(prefix="stack-obf-") as td:
        root = Path(td)
        host_runtime(args.clang, args.opt, plugin, root)
        aarch64_checks(args.clang, args.opt, plugin, args.objdump, root)

    print("stackobf tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
