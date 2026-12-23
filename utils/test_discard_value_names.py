#!/usr/bin/env python3
"""Release-Clang discard-value-names regression for the v0.6 pipeline.

Release Clang sets LLVMContext::shouldDiscardValueNames(), so Instruction,
BasicBlock, AllocaInst and Argument names become "". This test compiles the
full v0.6 -obf-default combo plus a vm()-annotated function under that mode
and checks that obfuscation, verification and runtime all succeed.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


OBF_DEFAULT = (
    "strenc(minlen=1,cipher=chacha,encfmt=1,mode=stack,zeroize=1),"
    "constenc(prob=55,maxSites=100,minAbs=3,encInt=1,encFP=0,wrapMBA=0),"
    "vcall(prob=100,maxSites=0,opaqueVTableNames=1,addDecoyEntries=1,"
    "decoyMin=4,decoyMax=8,varyIndexPerCallsite=1,indexStrength=3,"
    "mergeVTables=1,encryptTable=1),"
    "substitution(loop=3,maxSites=0),"
    "mba(preset=high,prob=75,maxDepth=3,maxSites=150,nonLinearWeight=50,"
    "sleCount=2,sleWeight=60,layeredBudget=2,poly=1),"
    "cmpobf(prob=70,level=2),shuffle(prob=60,maxSites=0),"
    "structaccess(prob=50,maxSites=0),rodatasplit(chunks=4,prob=70),"
    "varsplit(prob=60,level=2),bbdup(prob=50,maxSites=0),"
    "outline(prob=50,min_insts=8,max_outlines=4),bogusfuncs(count=6,prob=60),"
    "fpart(minBlocks=2,minInsts=12,maxBlocks=16,maxInsts=160),"
    "fw(prob=70,maxSites=0),indbr(level=3,scope=function),"
    "icall(level=2,scope=function),indgv(level=3,scope=function)"
)

HOST_SRC = r"""
#include <stdio.h>
#include <stdint.h>

static int g_counter = 7;
static const char *g_tag = "dvn-secret-tag";

struct Pair {
    int a;
    int b;
    int pad;
};

struct Acc {
    struct Pair p;
    int extra;
};

class Base {
public:
    virtual ~Base() {}
    virtual int mix(int x) const { return x + 3; }
};

class Derived : public Base {
public:
    int mix(int x) const override { return x * 2 + 5; }
};

__attribute__((noinline, annotate("obf: vm(hardened=1)")))
int vm_mix(int x, int y) {
    int a = x + y;
    int b = x - y;
    int c = x ^ y;
    if (a > b)
        return a + c;
    return b - c;
}

__attribute__((noinline))
int combo_user(int x, int y) {
    struct Acc acc;
    acc.p.a = x + g_counter;
    acc.p.b = y ^ g_counter;
    acc.extra = acc.p.a + acc.p.b;
    Derived d;
    Base *b = &d;
    int v = b->mix(acc.extra);
    const char *tag = g_tag;
    int s = v + (int)tag[0] + (int)tag[1];
    for (int i = 0; i < 6; ++i) {
        if ((s + i) & 1)
            s += acc.p.a - i;
        else
            s ^= acc.p.b + i;
    }
    return s + vm_mix(x, y);
}

int main(void) {
    printf("%d %d %d\n", combo_user(9, 4), combo_user(-3, 8), vm_mix(5, 2));
    return 0;
}
"""

AA_SRC = r"""
static int g_counter = 7;

struct Pair {
    int a;
    int b;
};

class Base {
public:
    virtual ~Base() {}
    virtual int mix(int x) const { return x + 3; }
};

class Derived : public Base {
public:
    int mix(int x) const override { return x * 2 + 5; }
};

__attribute__((noinline, annotate("obf: vm(hardened=1)")))
int vm_mix(int x, int y) {
    int a = x + y;
    int b = x - y;
    if (a > b)
        return a + (x ^ y);
    return b - (x ^ y);
}

__attribute__((noinline))
int combo_user(int x, int y) {
    struct Pair p;
    p.a = x + g_counter;
    p.b = y ^ g_counter;
    Derived d;
    Base *b = &d;
    return b->mix(p.a + p.b) + vm_mix(x, y);
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def assert_clean_ir(ir: str, label: str) -> None:
    if "<null operand" in ir or "null operand!" in ir:
        raise AssertionError(f"{label}: IR contains a null operand")
    if re.search(r"store volatile [^,\n]+, <null", ir):
        raise AssertionError(f"{label}: volatile store has a null pointer")
    if re.search(r"=\s*load volatile [^,\n]*, align", ir):
        raise AssertionError(f"{label}: volatile load is missing its pointer")


def obfuscate_opt(opt: str, plugin: str, bc: Path, obf_bc: Path, obf_ll: Path) -> str:
    # opt cannot parse textual IR when the Context discards named values, so
    # the discard-value-names path consumes bitcode, matching Release Clang.
    run([
        opt, "-discard-value-names", f"-load-pass-plugin={plugin}",
        "-passes=obfuscation", "-obf-seed=1", "-obf-deterministic",
        "-obf-verify", f"-obf-default={OBF_DEFAULT}",
        "-obf-exclude=vm_mix",
        str(bc), "-o", str(obf_bc),
    ])
    run([opt, "-discard-value-names", "-passes=verify", "-disable-output", str(obf_bc)])
    run([opt, "-S", str(obf_bc), "-o", str(obf_ll)])
    ir = obf_ll.read_text()
    assert_clean_ir(ir, str(obf_ll))
    return ir


def host_runtime(clang: str, clangxx: str, opt: str, plugin: str, root: Path) -> None:
    src = root / "dvn_host.cpp"
    src.write_text(HOST_SRC)
    base = root / "dvn_host.base"
    run([clangxx, "-O0", str(src), "-o", str(base)])
    baseline = run([str(base)]).stdout

    bc = root / "dvn_host.bc"
    run([clangxx, "-O0", "-emit-llvm", "-c", "-Xclang", "-discard-value-names",
         str(src), "-o", str(bc)])

    obf_bc = root / "dvn_host.obf.bc"
    obf = root / "dvn_host.obf.ll"
    obfuscate_opt(opt, plugin, bc, obf_bc, obf)

    plugin_ll = root / "dvn_host.plugin.ll"
    run([
        clangxx, "-O0", "-S", "-emit-llvm",
        "-Xclang", "-discard-value-names",
        "-Xclang", "-load", "-Xclang", plugin,
        f"-fpass-plugin={plugin}",
        "-mllvm", "-enable-obfuscation",
        "-mllvm", f"-obf-default={OBF_DEFAULT}",
        "-mllvm", "-obf-exclude=vm_mix",
        "-mllvm", "-obf-seed=1",
        "-mllvm", "-obf-deterministic",
        "-mllvm", "-obf-verify",
        str(src), "-o", str(plugin_ll),
    ])
    plugin_ir = plugin_ll.read_text()
    assert_clean_ir(plugin_ir, "clang++ plugin IR")
    run([opt, "-passes=verify", "-disable-output", str(plugin_ll)])

    for optlvl in ("-O0", "-O2"):
        exe = root / f"dvn_host{optlvl}"
        run([clangxx, optlvl, str(obf), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != baseline:
            raise AssertionError(
                f"host runtime mismatch at {optlvl}: {got!r} vs {baseline!r}")
        plugin_exe = root / f"dvn_host_plugin{optlvl}"
        run([clangxx, optlvl, str(plugin_ll), "-o", str(plugin_exe)])
        plugin_got = run([str(plugin_exe)]).stdout
        if plugin_got != baseline:
            raise AssertionError(
                f"clang++ plugin runtime mismatch at {optlvl}: "
                f"{plugin_got!r} vs {baseline!r}")
    print("host x86_64 discard-value-names runtime: PASS")


def aarch64_objects(clangxx: str, opt: str, plugin: str, root: Path) -> None:
    src = root / "dvn_aa.cpp"
    src.write_text(AA_SRC)
    bc = root / "dvn_aa.bc"
    run([
        clangxx, "--target=aarch64-none-linux-android24", "-fPIC",
        "-ffreestanding", "-O0", "-emit-llvm", "-c",
        "-Xclang", "-discard-value-names",
        str(src), "-o", str(bc),
    ])
    obf_bc = root / "dvn_aa.obf.bc"
    obf = root / "dvn_aa.obf.ll"
    obfuscate_opt(opt, plugin, bc, obf_bc, obf)
    for optlvl in ("-O0", "-O2"):
        obj = root / f"dvn_aa{optlvl}.o"
        run([
            clangxx, "--target=aarch64-none-linux-android24", "-fPIC",
            "-ffreestanding", optlvl, "-c", str(obf), "-o", str(obj),
        ])
        if not obj.exists() or obj.stat().st_size == 0:
            raise AssertionError(f"AArch64 object missing at {optlvl}")
    print("AArch64 Android discard-value-names objects: PASS")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--clangxx", default="clang++-21")
    ap.add_argument("--opt", default="opt-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="obf-discard-value-names-") as td:
        root = Path(td)
        host_runtime(args.clang, args.clangxx, args.opt, plugin, root)
        aarch64_objects(args.clangxx, args.opt, plugin, root)
    print("discard-value-names tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
