#!/usr/bin/env python3
"""Verify per-function watermark anchors survive -O2, strenc and indgv."""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


SOURCE = r"""
#include <stdio.h>

__attribute__((noinline, annotate("obf: watermark(text=\"Protected by Yan\")")))
int marked_quoted(int x) {
    return x * 3 + 7;
}

__attribute__((noinline, annotate("obf: watermark(text=Protected_by_Yan)")))
int marked_plain(int x) {
    return x * 5 + 11;
}

__attribute__((noinline, annotate("obf: watermark")))
int marked_default(int x) {
    return x * 7 + 13;
}

__attribute__((noinline, annotate("obf: watermark(msg=\"Alias Msg Mark\")")))
int marked_msg(int x) {
    return x * 9 + 17;
}

__attribute__((noinline, annotate("obf: watermark(value=Alias_Value_Mark)")))
int marked_value(int x) {
    return x * 11 + 19;
}

__attribute__((noinline, annotate("obf: watermark(text=HelloMark,budgetmax=5)")))
int marked_budget(int x) {
    return x * 17 + 29;
}

__attribute__((noinline, annotate("obf: watermark(text=\"Combo Mark\"), mba, flattening(minBlocks=2), strenc, indgv")))
int marked_combo(int x) {
    const char *s = "combo-secret-string";
    return x + (int)s[0];
}

__attribute__((noinline))
int unmarked(int x) {
    return x * 13 + 23;
}

int main(void) {
    int v = marked_quoted(1) + marked_plain(2) + marked_default(3) +
            marked_msg(4) + marked_value(5) + marked_combo(6) + unmarked(7) +
            marked_budget(8);
    printf("%d\n", v);
    return 0;
}
"""

EMPTY_SOURCE = r"""
__attribute__((noinline, annotate("obf: watermark")))
int lonely(int x) { return x + 1; }
int main(void) { return lonely(1) == 2 ? 0 : 1; }
"""


def run(cmd, **kwargs):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, text=True, **kwargs)


def capture(cmd):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.check_output(cmd, text=True)


def find_tool(name: str) -> str:
    for candidate in (f"{name}-21", name):
        path = shutil.which(candidate)
        if path:
            return path
    raise SystemExit(f"missing tool: {name}")


def plugin_args(plugin: Path) -> list[str]:
    return [
        "-Xclang", "-load", "-Xclang", str(plugin),
        "-fpass-plugin=" + str(plugin),
        "-mllvm", "-enable-obfuscation",
        "-mllvm", "-obf-verify",
        "-mllvm", "-obf-seed=1",
        "-mllvm", "-obf-deterministic",
    ]


def extract_fn(ir: str, name: str) -> str:
    needle = f"@{name}("
    start = ir.find(needle)
    if start < 0:
        raise AssertionError(f"function {name} not found in IR")
    brace = ir.find("{", start)
    depth = 0
    for i, ch in enumerate(ir[brace:], brace):
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return ir[start : i + 1]
    raise AssertionError(f"unterminated function {name}")


def assert_anchor(body: str, name: str) -> None:
    if "obf.wm.slot" not in body:
        raise AssertionError(f"{name}: missing watermark slot")
    if "store volatile ptr" not in body and "store volatile" not in body:
        raise AssertionError(f"{name}: missing volatile watermark store")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin", required=True, type=Path)
    parser.add_argument("--clang", default=None)
    args = parser.parse_args()
    plugin = args.plugin.resolve()
    if not plugin.is_file():
        raise SystemExit(f"plugin not found: {plugin}")

    clang = args.clang or find_tool("clang")
    opt = find_tool("opt")
    objdump = find_tool("llvm-objdump")

    with tempfile.TemporaryDirectory(prefix="fn-watermark-") as tmp:
        root = Path(tmp)
        src = root / "watermark.c"
        src.write_text(SOURCE)
        ll = root / "watermark.ll"
        obf = root / "watermark.obf.ll"
        exe = root / "watermark"
        default_text = "Default Module Mark"

        run([
            clang, "-O0", "-emit-llvm", "-S", str(src), "-o", str(ll),
        ])
        proc = subprocess.run(
            [
                opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-verify", "-obf-seed=1", "-obf-deterministic",
                f"-obf-watermark={default_text}",
                "-S", str(ll), "-o", str(obf),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "watermark accepts only one of text" in warn:
            raise AssertionError(
                "budgetmax was counted as a second watermark text key:\n" + warn
            )
        ir = obf.read_text()

        if "Protected by Yan" not in ir:
            raise AssertionError("quoted watermark text missing from IR")
        if "Protected_by_Yan" not in ir:
            raise AssertionError("plain watermark text missing from IR")
        if default_text not in ir:
            raise AssertionError("inherited -obf-watermark text missing from IR")
        if "Alias Msg Mark" not in ir:
            raise AssertionError("msg= alias text missing from IR")
        if "Alias_Value_Mark" not in ir:
            raise AssertionError("value= alias text missing from IR")
        # budgetmax=5 is intentionally tiny: the validator must accept the
        # annotation even if the later IR budget prevents planting a slot.
        if "Error: watermark" in warn:
            raise AssertionError("watermark(text=HelloMark,budgetmax=5) was rejected:\n" + warn)
        if "Combo Mark" not in ir:
            raise AssertionError("combo watermark text missing from IR")
        if "combo-secret-string" in ir:
            raise AssertionError("strenc failed to encrypt the combo secret")
        if "@__archaic_watermark" not in ir:
            raise AssertionError("module-level -obf-watermark was not emitted")

        for name in (
            "marked_quoted", "marked_plain", "marked_default",
            "marked_msg", "marked_value", "marked_combo",
        ):
            assert_anchor(extract_fn(ir, name), name)
        budget_body = extract_fn(ir, "marked_budget")
        budget_planted = "obf.wm.slot" in budget_body

        unmarked = extract_fn(ir, "unmarked")
        if "obf.wm.slot" in unmarked:
            raise AssertionError("unannotated function received a watermark anchor")

        combo = extract_fn(ir, "marked_combo")
        if "Combo Mark" not in ir:
            raise AssertionError("combo watermark was encrypted or dropped")
        if "obf.wm.ptr" not in combo and "store volatile" not in combo:
            raise AssertionError("combo function lost the direct watermark reference")

        run([
            clang, "-O2", str(src), "-o", str(exe),
            *plugin_args(plugin),
            "-mllvm", f"-obf-watermark={default_text}",
        ])
        strings_out = capture(["strings", str(exe)])
        for text in (
            "Protected by Yan", "Protected_by_Yan", default_text,
            "Alias Msg Mark", "Alias_Value_Mark", "Combo Mark",
        ):
            if text not in strings_out:
                raise AssertionError(f"-O2 binary lost plaintext {text!r}")
        if budget_planted and "HelloMark" not in strings_out:
            raise AssertionError("-O2 binary lost HelloMark watermark")
        if "combo-secret-string" in strings_out:
            raise AssertionError("-O2 binary still contains the strenc secret")

        baseline = capture([str(exe)]).strip()
        plain_exe = root / "watermark.plain"
        run([clang, "-O2", str(src), "-o", str(plain_exe)])
        if capture([str(plain_exe)]).strip() != baseline:
            raise AssertionError("watermark changed observable program output")

        dump = capture([objdump, "-d", str(exe)])
        if "Protected by Yan" not in strings_out:
            raise AssertionError("objdump prerequisite strings check failed")
        # A surviving pointer materialization references the watermark bytes.
        if "lea" not in dump.lower() and "adrp" not in dump.lower():
            # Host x86_64 should emit LEA; keep the check informative if a
            # different relocation form is used, as long as the string lives.
            print("note: no LEA/ADRP mnemonic found; relying on strings+IR")

        empty_src = root / "empty.c"
        empty_src.write_text(EMPTY_SOURCE)
        empty_ll = root / "empty.ll"
        empty_obf = root / "empty.obf.ll"
        run([clang, "-O0", "-emit-llvm", "-S", str(empty_src), "-o", str(empty_ll)])
        proc = subprocess.run(
            [
                opt, f"-load-pass-plugin={plugin}", "-passes=obfuscation",
                "-obf-verify", "-S", str(empty_ll), "-o", str(empty_obf),
            ],
            check=True, text=True, capture_output=True,
        )
        warn = (proc.stderr or "") + (proc.stdout or "")
        if "warning: watermark:" not in warn:
            raise AssertionError("empty watermark did not warn cleanly:\n" + warn)
        empty_ir = empty_obf.read_text()
        if "obf.wm.slot" in extract_fn(empty_ir, "lonely"):
            raise AssertionError("empty watermark still planted an anchor")

        default_src = root / "default.c"
        default_src.write_text(
            "__attribute__((noinline)) int only_default(int x) { return x + 4; }\n"
            "int main(void) { return only_default(1); }\n"
        )
        default_exe = root / "default"
        run([
            clang, "-O2", str(default_src), "-o", str(default_exe),
            *plugin_args(plugin),
            "-mllvm", "-obf-default=watermark",
            "-mllvm", "-obf-watermark=DefaultOnlyMark",
        ])
        if "DefaultOnlyMark" not in capture(["strings", str(default_exe)]):
            raise AssertionError("-obf-default=watermark did not emit the inherited text")

    print("PASS function watermark")
    return 0


if __name__ == "__main__":
    sys.exit(main())
