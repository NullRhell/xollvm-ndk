#!/usr/bin/env python3
"""PIC relative-table checks for indbr on host x86_64 and AArch64 Android."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: indbr(level=3,scope=function)")))
int multi_branch(int x, int y) {
    int acc = x;
    if (x > y)
        acc += y * 3;
    else
        acc -= y;
    if (acc & 1)
        acc ^= 0x5a;
    else
        acc += 7;
    if (acc > 100)
        acc -= 11;
    else if (acc < 0)
        acc += 13;
    else
        acc ^= 0x33;
    return acc + x - y;
}

int main(void) {
    printf("%d %d %d\n", multi_branch(9, 4), multi_branch(-3, 8),
           multi_branch(0, 0));
    return 0;
}
"""

AA_SRC = r"""
int multi_branch(int x, int y) {
    int acc = x;
    if (x > y)
        acc += y * 3;
    else
        acc -= y;
    if (acc & 1)
        acc ^= 0x5a;
    else
        acc += 7;
    if (acc > 100)
        acc -= 11;
    else if (acc < 0)
        acc += 13;
    else
        acc ^= 0x33;
    return acc + x - y;
}
"""


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, capture_output=True, **kw)


def extract_fn(ir: str, name: str) -> str:
    match = re.search(
        rf"define\b[^@]*@{re.escape(name)}\b.*?^\}}", ir, re.M | re.S)
    if not match:
        raise AssertionError(f"missing function @{name}")
    return match.group(0)


def host_checks(clang: str, opt: str, plugin: str, root: Path) -> None:
    src = root / "indbr_host.c"
    src.write_text(SRC)
    baseline = run([clang, "-O0", str(src), "-o", str(root / "base")]).stdout
    base_out = run([str(root / "base")]).stdout

    ll = root / "indbr_host.ll"
    run([clang, "-O0", "-fPIC", "-ffunction-sections", "-S", "-emit-llvm",
         str(src), "-o", str(ll)])
    obf = root / "indbr_host.obf.ll"
    run([
        opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
        "-obf-seed=1", "-obf-deterministic", "-obf-verify",
        "-S", str(ll), "-o", str(obf),
    ])
    run([opt, "-passes=verify", "-disable-output", str(obf)])
    ir = obf.read_text()
    body = extract_fn(ir, "multi_branch")
    if "indirectbr" not in body:
        raise AssertionError("host indbr did not emit indirectbr")
    if "blockaddress" in body:
        raise AssertionError("host indbr still materializes blockaddress in the function body")
    if ".obf.indbr.t." not in ir:
        raise AssertionError("host indbr did not emit the relative offset table")

    for optlvl in ("-O0", "-O2"):
        exe = root / f"obf{optlvl}"
        run([clang, optlvl, "-fPIC", "-ffunction-sections", str(obf), "-o", str(exe)])
        got = run([str(exe)]).stdout
        if got != base_out:
            raise AssertionError(
                f"host runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")
    print("host x86_64 indbr PIC checks: PASS")
    _ = baseline


def aarch64_checks(clang: str, opt: str, plugin: str, objdump: str,
                   readobj: str, root: Path) -> None:
    src = root / "indbr_aa.c"
    src.write_text(AA_SRC)
    ll = root / "indbr_aa.ll"
    run([
        clang, "--target=aarch64-none-linux-android24", "-fPIC",
        "-ffunction-sections", "-fdata-sections", "-O0", "-S", "-emit-llvm",
        str(src), "-o", str(ll),
    ])
    obf = root / "indbr_aa.obf.ll"
    run([
        opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
        "-obf-seed=1", "-obf-deterministic", "-obf-verify",
        "-obf-default=indbr(level=3,scope=function)",
        "-S", str(ll), "-o", str(obf),
    ])
    run([opt, "-passes=verify", "-disable-output", str(obf)])
    ir = obf.read_text()
    body = extract_fn(ir, "multi_branch")
    if "blockaddress" in body:
        raise AssertionError("AArch64 IR still materializes blockaddress in multi_branch")
    if "indirectbr" not in body:
        raise AssertionError("AArch64 IR is missing indirectbr")

    for optlvl, tag in (("-O0", "o0"), ("-O2", "o2")):
        obj = root / f"indbr_aa.{tag}.o"
        run([
            clang, "--target=aarch64-none-linux-android24", "-fPIC",
            "-ffunction-sections", "-fdata-sections", optlvl, "-c",
            str(obf), "-o", str(obj),
        ])
        dump = run([objdump, "-d", "-r", f"--disassemble-symbols=multi_branch",
                    str(obj)]).stdout
        relocs = run([readobj, "-r", str(obj)]).stdout
        if not re.search(r"\bbr\tx[0-9]+", dump):
            raise AssertionError(f"AArch64 {optlvl} is missing BR Xn")
        body_relocs = []
        in_fn = False
        for line in relocs.splitlines():
            if ".rela.text.multi_branch" in line:
                in_fn = True
                continue
            if in_fn and (line.startswith("  Section") or line.strip() == "}"):
                break
            if in_fn and "R_AARCH64_" in line:
                body_relocs.append(line.strip())
        if not body_relocs:
            raise AssertionError(f"AArch64 {optlvl} function has no relocations to inspect")
        for line in body_relocs:
            if "R_AARCH64_RELATIVE" in line:
                raise AssertionError(f"AArch64 {optlvl} leaked R_AARCH64_RELATIVE: {line}")
            if re.search(r"\.text\.multi_branch\s*\+", line):
                raise AssertionError(
                    f"AArch64 {optlvl} still relocates an intra-function block: {line}")
            allowed = (
                ".obf.indbr.t." in line
                or ".obf.indbr.m." in line
                or ".obf.indbr.s." in line
                or ".obf.indbr.sh." in line
                or ".obf.indbr.k." in line
                or ".obf.sdec." in line
                or ".obf.kdec." in line
                or re.search(r"\bmulti_branch\b", line)
            )
            if not allowed:
                raise AssertionError(
                    f"AArch64 {optlvl} unexpected function relocation: {line}")
            if ("R_AARCH64_ADR_PREL_PG_HI21" in line
                    or "R_AARCH64_ADD_ABS_LO12_NC" in line):
                if ".text.multi_branch" in line:
                    raise AssertionError(
                        f"AArch64 {optlvl} ADRP/ADD still targets a block label: {line}")
        if "R_AARCH64_RELATIVE" in relocs:
            raise AssertionError(f"AArch64 {optlvl} object contains R_AARCH64_RELATIVE")
        print(f"AArch64 Android {optlvl} indbr PIC checks: PASS")
        print(dump)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", required=True)
    ap.add_argument("--clang", default="clang-21")
    ap.add_argument("--opt", default="opt-21")
    ap.add_argument("--objdump", default="llvm-objdump-21")
    ap.add_argument("--readobj", default="llvm-readobj-21")
    args = ap.parse_args()
    plugin = str(Path(args.plugin).resolve())

    with tempfile.TemporaryDirectory(prefix="obf-indbr-pic-") as td:
        root = Path(td)
        host_checks(args.clang, args.opt, plugin, root)
        aarch64_checks(args.clang, args.opt, plugin, args.objdump,
                       args.readobj, root)
    print("indbr PIC relative-table tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
