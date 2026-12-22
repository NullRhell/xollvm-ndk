#!/usr/bin/env python3
"""IR + runtime checks for strenc(mode=stack, zeroize=1) (LLVM 21)."""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


SRC = r"""
#include <stdio.h>
#include <string.h>

__attribute__((noinline, annotate("obf: strenc(mode=stack,zeroize=1,minlen=4)")))
int stack_use(void) {
    const char *a = "stack-secret-alpha";
    const char *b = "stack-secret-bravo";
    int n = 0;
    while (a[n]) n++;
    while (b[n]) n++;
    return n + (a[0] == 's') + (b[1] == 't');
}

__attribute__((noinline, annotate("obf: strenc(mode=stack,zeroize=1,minlen=4)")))
const char *escape_ret(void) {
    return "escaped-literal-value";
}

int main(void) {
    int acc = stack_use();
    const char *e = escape_ret();
    while (*e) { acc++; e++; }
    printf("%d\n", acc);
    return 0;
}
"""

DEFAULT_SRC = r"""
#include <stdio.h>
__attribute__((noinline))
int default_stack(void) {
    const char *s = "default-stack-string";
    int n = 0;
    while (s[n]) n++;
    return n + s[0];
}
int main(void) {
    printf("%d\n", default_stack());
    return 0;
}
"""

GLOBAL_SRC = r"""
#include <stdio.h>
__attribute__((noinline, annotate("obf: strenc(minlen=4)")))
int global_mode(void) {
    const char *s = "compat-global-string";
    int n = 0;
    while (s[n]) n++;
    return n + s[0];
}
int main(void) {
    printf("%d\n", global_mode());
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

    with tempfile.TemporaryDirectory(prefix="strenc-stack-") as td:
        root = Path(td)
        csrc = root / "stack.c"
        csrc.write_text(SRC)
        baseline = root / "baseline"
        run([args.clang, "-O0", str(csrc), "-o", str(baseline)])
        base_out = run([str(baseline)]).stdout

        ll = root / "stack.ll"
        compile_ir(args.clang, csrc, ll)
        obf_ll = root / "stack.obf.ll"
        obfuscate(args.opt, plugin, ll, obf_ll, [])
        ir = obf_ll.read_text()
        body = find_fn_body(ir, "stack_use")
        if "strenc.buf" not in body and "alloca" not in body:
            raise AssertionError("mode=stack did not decrypt into a stack buffer")
        if "store volatile" not in body:
            raise AssertionError("zeroize=1 did not emit volatile clears:\n" + body)
        if "stack-secret-alpha" in ir or "stack-secret-bravo" in ir:
            raise AssertionError("plaintext stack strings survived in IR")
        verify_ir(args.opt, obf_ll)

        for optlvl in ("-O0", "-O2"):
            exe = root / f"stack{optlvl}"
            run([args.clang, optlvl, str(obf_ll), "-o", str(exe)])
            got = run([str(exe)]).stdout
            if got != base_out:
                raise AssertionError(
                    f"runtime mismatch at {optlvl}: {got!r} vs {base_out!r}")

        warn_ll = root / "warn.ll"
        proc = subprocess.run(
            [
                args.opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-default=strenc(not_a_real_flag=1)",
                "-S", str(ll), "-o", str(warn_ll),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "unknown parameter" not in warn or "strenc" not in warn:
            raise AssertionError("strenc unknown-parameter warning missing:\n" + warn)

        default_src = root / "default.c"
        default_src.write_text(DEFAULT_SRC)
        default_ll = root / "default.ll"
        compile_ir(args.clang, default_src, default_ll)
        default_base = root / "default.base"
        run([args.clang, "-O0", str(default_src), "-o", str(default_base)])
        default_out = run([str(default_base)]).stdout
        default_obf = root / "default.obf.ll"
        obfuscate(args.opt, plugin, default_ll, default_obf,
                  ["-obf-default=strenc(mode=stack,zeroize=1)"])
        default_ir = default_obf.read_text()
        if "store volatile" not in default_ir:
            raise AssertionError("-obf-default stack/zeroize missed volatile clears")
        verify_ir(args.opt, default_obf)
        default_exe = root / "default"
        run([args.clang, "-O2", str(default_obf), "-o", str(default_exe)])
        if run([str(default_exe)]).stdout != default_out:
            raise AssertionError("-obf-default=strenc(mode=stack) changed runtime")

        glob_src = root / "global.c"
        glob_src.write_text(GLOBAL_SRC)
        glob_ll = root / "global.ll"
        compile_ir(args.clang, glob_src, glob_ll)
        glob_base = root / "global.base"
        run([args.clang, "-O0", str(glob_src), "-o", str(glob_base)])
        glob_out = run([str(glob_base)]).stdout
        glob_obf = root / "global.obf.ll"
        obfuscate(args.opt, plugin, glob_ll, glob_obf, [])
        verify_ir(args.opt, glob_obf)
        glob_exe = root / "global"
        run([args.clang, "-O2", str(glob_obf), "-o", str(glob_exe)])
        if run([str(glob_exe)]).stdout != glob_out:
            raise AssertionError("default strenc mode=global changed runtime")

    print("strenc stack tests: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.stderr.write(e.stdout or "")
        sys.stderr.write(e.stderr or "")
        raise
