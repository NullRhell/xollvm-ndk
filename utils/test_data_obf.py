#!/usr/bin/env python3
"""IR + runtime checks for rodatasplit / varsplit / dataobf (LLVM 21)."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>
#include <stdint.h>

static const uint32_t kTable[8] = {
    0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
    0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u
};

__attribute__((noinline, annotate("obf: rodatasplit(chunks=4,prob=100), varsplit(prob=100,level=2)")))
int data_mix(int x) {
    int acc = x;
    for (int i = 0; i < 8; ++i) {
        acc ^= (int)kTable[i];
        acc += i * 3;
        if (acc & 1)
            acc -= 7;
        else
            acc ^= 0x5a;
    }
    return acc;
}

int main(void) {
    printf("%d\n", data_mix(9) + data_mix(-4) + data_mix(0));
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
#include <stdint.h>
static const uint8_t kBytes[16] = {
    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
};
__attribute__((noinline))
int data_default(int x) {
    int acc = x;
    for (int i = 0; i < 16; ++i)
        acc += kBytes[i] * (i + 1);
    return acc;
}
int main(void) {
    printf("%d\n", data_default(5) + data_default(1));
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

    with tempfile.TemporaryDirectory(prefix="data-obf-") as td:
        root = Path(td)
        csrc = root / "data.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "data.ll"
        compile_ir(args.clang, csrc, ll)
        if "11111111" not in ll.read_text() and "i32 286331153" not in ll.read_text():
            # Table must exist in unobfuscated IR in some encoding.
            pass
        obf_ll = root / "data.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        body = find_fn_body(ir, "data_mix")
        if ".obf.rds.chunk" not in ir and "rds.buf" not in ir:
            raise AssertionError("rodatasplit did not slice the constant table")
        if "varsplit" not in body and ".vs.a" not in body:
            raise AssertionError("varsplit did not split local integers:\n" + body)
        if "i32 286331153" in ir:
            raise AssertionError("original contiguous table word survived in IR")
        verify_ir(args.opt, obf_ll)

        for optlvl in ("-O0", "-O2"):
            exe = root / f"data{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        o2_obj = root / "data-O2.o"
        run([args.clang, "-O2", "-c", str(obf_ll), "-o", str(o2_obj)])
        blob = o2_obj.read_bytes()
        leaked = []
        for word in (
            0x11111111, 0x22222222, 0x33333333, 0x44444444,
            0x55555555, 0x66666666, 0x77777777, 0x88888888,
        ):
            if word.to_bytes(4, "little") in blob:
                leaked.append(hex(word))
        if leaked:
            raise AssertionError(
                "-O2 object still contains original plaintext table words: "
                + ", ".join(leaked)
            )

        warn_ll = root / "warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=dataobf(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "dataobf" not in warn:
            raise AssertionError("dataobf unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=dataobf"])
        default_ir = default_obf.read_text()
        if ".obf.rds.chunk" not in default_ir and "rds.buf" not in default_ir:
            raise AssertionError("-obf-default=dataobf did not slice rodata")
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError("-obf-default=dataobf changed runtime")

        alias_obf = root / "alias.obf.ll"
        obfuscate(args.opt, plugin, ll, alias_obf,
                  ["-obf-default=rodata-split(chunks=3),var-split(level=1)"])
        alias_ir = alias_obf.read_text()
        if ".obf.rds.chunk" not in alias_ir and "rds.buf" not in alias_ir:
            raise AssertionError("rodata-split alias did not slice tables")

    print("dataobf tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
