#!/usr/bin/env python3
"""v0.6 Phase A checks: hidden JNI/Unity leaks, opaque signatures, twin BCF."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


UNITY_SRC = r"""
typedef int jint;
struct JNIInvokeInterface {
    void *reserved0;
    void *reserved1;
    void *reserved2;
    jint (*DestroyJavaVM)(void *);
    jint (*AttachCurrentThread)(void *, void **, void *);
    jint (*DetachCurrentThread)(void *);
    jint (*GetEnv)(void *, void **, jint);
    jint (*AttachCurrentThreadAsDaemon)(void *, void **, void *);
};
typedef const struct JNIInvokeInterface *JavaVM;

extern int dlclose(void *);
void *g_unityHandle;
void set_unity(void *p) { g_unityHandle = p; }

__attribute__((noinline, annotate("obf: icall(level=2,scope=function,external=include),indgv(level=3,scope=function),structaccess(prob=100,maxSites=0),indbr(level=3,scope=function)")))
void UnloadUnityLibrary(void) {
    if (g_unityHandle) {
        dlclose(g_unityHandle);
        g_unityHandle = 0;
    }
}

__attribute__((noinline, annotate("obf: icall(level=2,scope=function,external=include),indgv(level=3,scope=function),structaccess(prob=100,maxSites=0),indbr(level=3,scope=function)")))
jint JNI_OnLoad(JavaVM vm, void *reserved) {
    void *env = 0;
    (void)reserved;
    if (!vm)
        return -1;
    if (vm->GetEnv((void *)vm, &env, 0x00010006) != 0)
        return -1;
    g_unityHandle = env;
    return 0x00010006;
}

__attribute__((noinline, annotate("obf: outline(prob=100,minInsts=1,maxOutlines=8),indgv(level=3,scope=function),icall(level=2,scope=function,external=include)")))
void UnloadOutlined(void) {
    if (g_unityHandle) {
        dlclose(g_unityHandle);
        g_unityHandle = 0;
    }
}
"""

OPAQUE_SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: bcf(prob=100,loop=1,twin_clone=1),adec(prob=100,strength=3,maxSites=24),sdiff(prob=100),substitution(loop=1)")))
int mix(int x, int y) {
    int a = x + y;
    int b = x * y;
    int c = a ^ b;
    if (c & 1) c += x;
    else c -= y;
    if (c > 10) c ^= 0x55;
    return c + a - b;
}

int main(void) {
    printf("%d %d %d\n", mix(3, 4), mix(-2, 9), mix(0, 0));
    return 0;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def extract_fn(dump: str, name: str) -> str:
    match = re.search(
        rf"^[0-9a-f]+ <{re.escape(name)}>:\n(.*?)(?=^[0-9a-f]+ <|\Z)",
        dump, re.M | re.S)
    if not match:
        raise AssertionError(f"missing disassembly for {name}")
    return match.group(1)


def aarch64_unity(clang: str, opt: str, plugin: str, objdump: str, root: Path) -> str:
    src = root / "unity.c"
    src.write_text(UNITY_SRC)
    ll = root / "unity.ll"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC",
         "-ffunction-sections", "-fdata-sections", "-O2", "-S", "-emit-llvm",
         str(src), "-o", str(ll)])
    obf = root / "unity.obf.ll"
    run([opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
         "-obf-seed=1", "-obf-deterministic", "-obf-verify",
         "-S", str(ll), "-o", str(obf)])
    ir = obf.read_text()
    if re.search(r"define[^\n]*@UnloadUnityLibrary\b.*?^\}$", ir, re.M | re.S):
        body = re.search(r"define[^\n]*@UnloadUnityLibrary\b.*?^\}$", ir, re.M | re.S).group(0)
        if "@g_unityHandle" in body:
            raise AssertionError("UnloadUnityLibrary still references g_unityHandle")
        if re.search(r"call\b[^\n]*@dlclose\b", body):
            raise AssertionError("UnloadUnityLibrary still has a direct dlclose call")
    outlined = re.findall(r"define[^\n]*@\.obf\.out\.[^\n]*\{.*?^\}", ir, re.M | re.S)
    for body in outlined:
        if "@g_unityHandle" in body:
            raise AssertionError("outlined helper still references g_unityHandle")
        if re.search(r"call\b[^\n]*@dlclose\b", body):
            raise AssertionError("outlined helper still has a direct dlclose call")
    jni = re.search(r"define[^\n]*@JNI_OnLoad\b.*?^\}$", ir, re.M | re.S)
    if not jni:
        raise AssertionError("JNI_OnLoad missing after obfuscation")
    if re.search(r"getelementptr[^\n]*i64 48\b", jni.group(0)):
        raise AssertionError("JNI_OnLoad still has a plain +0x30/48 GEP")

    obj = root / "unity.o"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC",
         "-ffunction-sections", "-fdata-sections", "-O2", "-c",
         str(obf), "-o", str(obj)])
    dump = run([objdump, "-d", "-r", str(obj)]).stdout
    unload = extract_fn(dump, "UnloadUnityLibrary")
    jni_dump = extract_fn(dump, "JNI_OnLoad")
    if re.search(r"\bbl\t.*dlclose", unload):
        raise AssertionError("UnloadUnityLibrary still has bl dlclose")
    if "g_unityHandle" in unload:
        raise AssertionError("UnloadUnityLibrary disassembly still names g_unityHandle")
    if re.search(r"ldr\t.*, \[x[0-9]+, #0x30\]", jni_dump):
        raise AssertionError("JNI_OnLoad still loads GetEnv with plain #0x30")
    # The backend may also sink a recovered +0x30 into an ADD immediate
    # just before the vtable load / BLR.
    blr = re.search(r"^(.*)blr\t", jni_dump, re.M | re.S)
    if blr and re.search(r"(add|eor|orr|sub)\t.*, #0x30\b", blr.group(1)[-500:]):
        raise AssertionError("JNI_OnLoad still materializes GetEnv +0x30 as a plain immediate")
    ctor_hits = []
    for line in dump.splitlines():
        if "R_AARCH64_" in line and "g_unityHandle" in line and ".init" in dump:
            ctor_hits.append(line)
    # Constructor bodies must not ADRP directly to g_unityHandle.
    in_ctor = False
    for line in dump.splitlines():
        if re.search(r"<.*indgv.*init>:", line):
            in_ctor = True
            continue
        if in_ctor and re.match(r"^[0-9a-f]+ <", line):
            in_ctor = False
        if in_ctor and "g_unityHandle" in line:
            raise AssertionError(f"indgv constructor still materializes g_unityHandle: {line}")
    print("AArch64 Unity/JNI leak checks: PASS")
    return dump


def opaque_and_twin(clang: str, opt: str, plugin: str, objdump: str, root: Path) -> None:
    src = root / "opaque.c"
    src.write_text(OPAQUE_SRC)
    base = root / "opaque.base"
    run([clang, "-O0", str(src), "-o", str(base)])
    baseline = run([str(base)]).stdout

    ll = root / "opaque.ll"
    run([clang, "-O0", "-S", "-emit-llvm", str(src), "-o", str(ll)])
    obf = root / "opaque.obf.ll"
    run([opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
         "-obf-seed=1", "-obf-deterministic", "-obf-verify",
         "-S", str(ll), "-o", str(obf)])
    ir = obf.read_text()
    if "9e3779b1" in ir.lower() or "-1640531535" in ir:
        raise AssertionError("obfuscated IR still contains 0x9e3779b1")
    if "sitofp" in ir or "fptoui" in ir:
        raise AssertionError("adec decoys still emit sitofp/fptoui")
    if re.search(r"mul i64 %[^,]+, %", ir) and "and i64" in ir and "icall.op.z" in ir:
        raise AssertionError("legacy x*(x+1)&1 opaque zero is still the only family")
    if "bcf.twin" not in ir:
        raise AssertionError("bcf twin_clone did not emit a diversified twin block")
    # Adjacent i32 allocas whose ptrtoints are XOR'd into a constant 4.
    if re.search(r"ptrtoint ptr %[^ ]+ to i64\n.*ptrtoint ptr %[^ ]+ to i64\n.*xor i64", ir):
        raise AssertionError("adjacent alloca ptrtoint XOR predicate is still present")

    for optlvl in ("-O0", "-O2"):
        exe = root / f"opaque{optlvl}"
        run([clang, optlvl, str(obf), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != baseline:
            raise AssertionError(f"twin BCF runtime mismatch at {optlvl}: {got!r} vs {baseline!r}")

    aa_src = root / "opaque_aa.c"
    aa_src.write_text(OPAQUE_SRC.replace("#include <stdio.h>\n", "")
                      .replace('printf("%d %d %d\\n", mix(3, 4), mix(-2, 9), mix(0, 0));\n    return 0;',
                               "return mix(3, 4) ^ mix(-2, 9) ^ mix(0, 0);"))
    aa_ll = root / "opaque.aa.ll"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC", "-O0",
         "-ffreestanding", "-S", "-emit-llvm", str(aa_src), "-o", str(aa_ll)])
    aa_obf = root / "opaque.aa.obf.ll"
    run([opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
         "-obf-seed=1", "-obf-deterministic", "-obf-verify",
         "-S", str(aa_ll), "-o", str(aa_obf)])
    aa = root / "opaque.aa.o"
    run([clang, "--target=aarch64-none-linux-android24", "-fPIC", "-O2",
         "-c", str(aa_obf), "-o", str(aa)])
    dump = run([objdump, "-d", str(aa)]).stdout
    # Adjacent frame slots x29-0x48 / x29-0x44 XOR'd into the constant 4.
    if re.search(r"ldur\t.*, \[x29, #-0x48\].*\n.*ldur\t.*, \[x29, #-0x44\].*\n.*eor",
                 dump):
        raise AssertionError("adjacent-alloca XOR==4 predicate is still present")
    if "9e3779b1" in dump.lower() or re.search(r"movk\tw[0-9]+, #0x9e37", dump):
        raise AssertionError("AArch64 dump still materializes 0x9e3779b1")
    if "scvtf" in dump or "fcvtzu" in dump:
        raise AssertionError("AArch64 dump still contains scvtf/fcvtzu decoy junk")
    print("opaque predicate / twin BCF checks: PASS")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    ap.add_argument("--objdump", default="llvm-objdump-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())
    with tempfile.TemporaryDirectory(prefix="obf-v06-phase-a-") as td:
        root = Path(td)
        aarch64_unity(args.clang, args.opt, plugin, args.objdump, root)
        opaque_and_twin(args.clang, args.opt, plugin, args.objdump, root)
    print("v0.6 Phase A tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
