#!/usr/bin/env python3
"""IR + runtime checks for the stub / exportstub pass (LLVM 21)."""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdint.h>
#include <stdio.h>

struct Pair { int64_t a; int64_t b; };
struct Big { int64_t a, b, c, d; };

__attribute__((visibility("default"), noinline))
int JNI_OnLoad(void *vm, void *reserved) {
    (void)reserved;
    return vm ? 0x10006 : -1;
}

__attribute__((visibility("default"), noinline))
int Java_com_example_Native_add(void *env, void *thiz, int a, int b) {
    (void)env; (void)thiz;
    return a + b + 7;
}

__attribute__((visibility("default"), noinline))
struct Pair make_pair(int x, int y) {
    struct Pair p;
    p.a = (int64_t)x * 3;
    p.b = (int64_t)y * 5;
    return p;
}

__attribute__((visibility("default"), noinline))
struct Big make_big(int x) {
    struct Big v;
    v.a = x; v.b = x + 1; v.c = x + 2; v.d = x + 3;
    return v;
}

__attribute__((visibility("default"), noinline))
int maybe_throw(int x) {
    if (x < 0) return -x;
    return x * 2;
}

static int hidden_helper(int x) {
    return x ^ 0x5a;
}

__attribute__((visibility("hidden"), noinline))
int hidden_export_like(int x) {
    return x + 11;
}

int main(void) {
    int acc = 0;
    acc += JNI_OnLoad((void *)(uintptr_t)1, 0);
    acc += Java_com_example_Native_add(0, 0, 4, 9);
    struct Pair p = make_pair(6, 8);
    acc += (int)(p.a + p.b);
    struct Big bg = make_big(10);
    acc += (int)(bg.a + bg.b + bg.c + bg.d);
    acc += maybe_throw(21);
    acc += maybe_throw(-3);
    acc += hidden_helper(3);
    acc += hidden_export_like(4);
    printf("%d\n", acc);
    return 0;
}
"""

CXX_SRC = r"""
#include <stdio.h>

__attribute__((visibility("default"), noinline))
int throws_impl(int x) {
    if (x == 0)
        throw 42;
    return x + 1;
}

__attribute__((visibility("default"), noinline))
int catcher(int x) {
    try {
        return throws_impl(x);
    } catch (int v) {
        return v;
    }
}

int main() {
    int a = catcher(7);
    int b = catcher(0);
    printf("%d %d\n", a, b);
    return (a == 8 && b == 42) ? 0 : 1;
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
    run(cmd)


def find_fn_body(ir: str, name: str) -> str:
    needle = f"@{name}("
    start = ir.find(f"define ")
    idx = 0
    while True:
        d = ir.find("define ", idx)
        if d < 0:
            raise AssertionError(f"missing define for {name}")
        line_end = ir.find("\n", d)
        header = ir[d:line_end]
        if needle in header or f"@{name}(" in header:
            end = ir.find("\n}", d)
            return ir[d:end + 2]
        idx = line_end + 1


def assert_stubbed(ir: str, name: str):
    body = find_fn_body(ir, name)
    # Direct stub: call @.obf.impl.*
    # After icall: the same forward call is indirect, so the impl name is gone
    # from the stub body but the original arithmetic must still be absent.
    forwarded = (".obf.impl." in body) or ("icall.target" in body)
    if not forwarded:
        raise AssertionError(f"{name} is not a forwarding stub:\n{body}")
    if name == "Java_com_example_Native_add" and "add i32" in body:
        raise AssertionError(f"{name} still contains its original arithmetic:\n{body}")
    if body.count("ret ") != 1:
        raise AssertionError(f"{name} stub is not a single-return forwarder:\n{body}")


def assert_not_stubbed(ir: str, name: str):
    body = find_fn_body(ir, name)
    if ".obf.impl." in body and "call" in body and body.count("\n") < 8:
        raise AssertionError(f"{name} was stubbed unexpectedly:\n{body}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--clangxx", default="clang++-21")
    ap.add_argument("--opt", default="opt-21")
    ap.add_argument("--lld", default="ld.lld-21")
    args = ap.parse_args()

    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="export-stub-") as td:
        root = Path(td)
        csrc = root / "jni.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "jni.ll"
        compile_ir(args.clang, csrc, ll)

        # 1) Per-function annotation via -obf-default exported-only.
        obf_ll = root / "jni.stub.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, ["-obf-default=stub(exported=1)"])
        ir = obf_ll.read_text()
        for name in ("JNI_OnLoad", "Java_com_example_Native_add", "make_pair",
                     "make_big", "maybe_throw", "main"):
            assert_stubbed(ir, name)
        big = find_fn_body(ir, "make_big")
        if "sret" not in ir:
            raise AssertionError("expected sret on large struct return ABI")
        # static / hidden must stay intact under exported=1
        helper = find_fn_body(ir, "hidden_helper")
        if ".obf.impl." in helper:
            raise AssertionError("static hidden_helper was stubbed under exported=1")
        hidden = find_fn_body(ir, "hidden_export_like")
        if ".obf.impl." in hidden:
            raise AssertionError("hidden-visibility function was stubbed under exported=1")
        if "internal" not in ir or "hidden" not in ir:
            raise AssertionError("extracted impl missing internal/hidden linkage")
        if "noinline" not in ir:
            raise AssertionError("extracted impl missing noinline")

        # Runtime identity at -O0 and -O2
        for optlvl in ("-O0", "-O2"):
            exe = root / f"jni.stub{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        # dynsym still exports JNI_OnLoad; impl is local after strip
        obj = root / "jni.stub.o"
        run([args.clang, "-O2", "-c", str(obf_ll), "-o", str(obj)])
        nm = run(["llvm-nm-21", "--defined-only", str(obj)]).stdout
        if "JNI_OnLoad" not in nm:
            raise AssertionError("JNI_OnLoad missing from symbol table")
        run(["llvm-strip-21", str(obj)])
        dyn = run(["llvm-nm-21", "-D", "--defined-only", str(obj)]).stdout
        # After strip of a .o, dynsym may be empty; link a shared object instead.
        so = root / "libjni.so"
        run([args.clang, "-O2", "-shared", "-fPIC", str(obf_ll), "-o", str(so),
             "-fuse-ld=lld"])
        run(["llvm-strip-21", str(so)])
        dyn = run(["llvm-nm-21", "-D", "--defined-only", str(so)]).stdout
        if "JNI_OnLoad" not in dyn:
            raise AssertionError(f"JNI_OnLoad not in .dynsym after strip:\n{dyn}")
        if "Java_com_example_Native_add" not in dyn:
            raise AssertionError("Java_ export missing from .dynsym after strip")
        if ".obf.impl." in dyn:
            raise AssertionError("internal impl leaked into .dynsym")

        # 2) CLI -obf-export-stub
        cli_ll = root / "jni.cli.ll"
        obfuscate(args.opt, plugin, ll, cli_ll, ["-obf-export-stub"])
        cli_ir = cli_ll.read_text()
        assert_stubbed(cli_ir, "JNI_OnLoad")
        if ".obf.impl." in find_fn_body(cli_ir, "hidden_helper"):
            raise AssertionError("static function stubbed by -obf-export-stub")

        # 3) Debug info
        dbg_ll = root / "jni.g.ll"
        compile_ir(args.clang, csrc, dbg_ll, extra=["-g"])
        dbg_obf = root / "jni.g.stub.ll"
        obfuscate(args.opt, plugin, dbg_ll, dbg_obf, ["-obf-export-stub"])
        run([args.clang, "-O2", "-g", str(dbg_obf), "-o", str(root / "jni.g")])

        # 4) Compose stub + icall + flattening + mba, link with lld -z defs -z text
        combo_ll = root / "jni.combo.ll"
        obfuscate(
            args.opt, plugin, ll, combo_ll,
            ["-obf-default=stub(exported=1),icall,flattening,mba"],
        )
        combo_exe = root / "jni.combo"
        run([
            args.clang, "-O2", str(combo_ll), "-o", str(combo_exe),
            "-fuse-ld=lld", "-Wl,-z,defs", "-Wl,-z,text",
        ])
        got = run([str(combo_exe)]).stdout
        if got != base_out:
            raise AssertionError(f"combo runtime mismatch: {got!r} vs {base_out!r}")

        # 5) C++ exceptions through the stub
        cxx = root / "eh.cpp"
        cxx.write_text(CXX_SRC)
        cxx_base = root / "eh.base"
        run([args.clangxx, "-O2", str(cxx), "-o", str(cxx_base)])
        cxx_base_out = run([str(cxx_base)]).stdout
        cxx_ll = root / "eh.ll"
        run([args.clangxx, "-S", "-emit-llvm", "-O0", str(cxx), "-o", str(cxx_ll)])
        cxx_obf = root / "eh.stub.ll"
        obfuscate(args.opt, plugin, cxx_ll, cxx_obf, ["-obf-export-stub"])
        cxx_exe = root / "eh.stub"
        run([args.clangxx, "-O2", str(cxx_obf), "-o", str(cxx_exe)])
        cxx_got = run([str(cxx_exe)]).stdout
        if cxx_got != cxx_base_out:
            raise AssertionError(f"EH mismatch: {cxx_got!r} vs {cxx_base_out!r}")
        if run([str(cxx_exe)]).returncode != 0:
            raise AssertionError("EH test returned non-zero")

        # 6) Per-function obf: stub on an internal function
        ann = root / "ann.c"
        ann.write_text(r"""
#include <stdio.h>
__attribute__((annotate("obf: stub"), noinline))
static int secret(int x) { return x * 9 + 1; }
int main(void) { printf("%d\n", secret(5)); return 0; }
""")
        ann_ll = root / "ann.ll"
        compile_ir(args.clang, ann, ann_ll)
        ann_obf = root / "ann.stub.ll"
        obfuscate(args.opt, plugin, ann_ll, ann_obf, [])
        ann_ir = ann_obf.read_text()
        if ".obf.impl." not in ann_ir:
            raise AssertionError("annotated static function was not stubbed")
        ann_exe = root / "ann"
        run([args.clang, "-O2", str(ann_obf), "-o", str(ann_exe)])
        if run([str(ann_exe)]).stdout.strip() != "46":
            raise AssertionError("annotated stub runtime failed")

        # 7) AArch64 ABI: sret/byval-style lowering + qemu runtime
        aarch64_clang = args.clang
        qemu = "qemu-aarch64"
        sysroot = "/usr/aarch64-linux-gnu"
        if Path("/usr/bin/qemu-aarch64").exists() and Path(sysroot).exists():
            aa_ll = root / "jni.aa.ll"
            run([aarch64_clang, "--target=aarch64-linux-gnu", "-S", "-emit-llvm",
                 "-O0", str(csrc), "-o", str(aa_ll)])
            aa_obf = root / "jni.aa.stub.ll"
            obfuscate(args.opt, plugin, aa_ll, aa_obf,
                      ["-obf-default=stub(exported=1),icall,flattening,mba"])
            aa_ir = aa_obf.read_text()
            assert_stubbed(aa_ir, "JNI_OnLoad")
            if "sret" not in aa_ir:
                raise AssertionError("AArch64 obfuscated IR lost sret")
            aa_base = root / "jni.aa.base"
            run([aarch64_clang, "--target=aarch64-linux-gnu", "-O2", str(csrc),
                 "-o", str(aa_base), "-fuse-ld=lld"])
            aa_base_out = run([qemu, "-L", sysroot, str(aa_base)]).stdout
            aa_exe = root / "jni.aa"
            run([aarch64_clang, "--target=aarch64-linux-gnu", "-O2", str(aa_obf),
                 "-o", str(aa_exe), "-fuse-ld=lld", "-Wl,-z,defs", "-Wl,-z,text"])
            aa_got = run([qemu, "-L", sysroot, str(aa_exe)]).stdout
            if aa_got != aa_base_out:
                raise AssertionError(
                    f"AArch64 runtime mismatch: {aa_got!r} vs {aa_base_out!r}")
        else:
            print("AArch64 qemu/sysroot not available; skipped cross runtime")

    print("export stub tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
