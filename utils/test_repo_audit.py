#!/usr/bin/env python3
"""Standalone audit checks that do not require a built LLVM toolchain.

Validates:
  * every llvm::cl::opt name declared in the obfuscator sources
  * USER.md / README.md references to those flags
  * workflow YAML parses
  * Python test modules compile
  * documented pass IDs exist in PassIds.h
"""

from __future__ import annotations

import ast
import py_compile
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

CL_OPT_RE = re.compile(
    r'cl::opt<[^>]+>\s*(?:\w+::)?\w+\s*\(\s*"([^"]+)"',
    re.MULTILINE,
)
# Also match split declarations:
#   cl::opt<bool> llvm::ObfVerify(
#       "obf-verify",
CL_OPT_SPLIT_RE = re.compile(
    r'cl::opt<[^>]+>[^(]*\(\s*\n\s*"([^"]+)"',
    re.MULTILINE,
)

DOC_FLAG_RE = re.compile(r"`(-{1,2}[A-Za-z0-9][A-Za-z0-9_-]*)")

# Flags documented as absent on this branch; mentioning them is allowed
# only together with an explicit "not implemented" note.
ABSENT_FLAGS = {
    "-obf-strip-debug",
    "-obf-debug-synthetic",
    "-obf-watermark",
}

# Test-runner flags live in utils/runner/cli.py, not llvm::cl::opt.
RUNNER_PREFIXES = ("--",)


def collect_cl_opts() -> set[str]:
    names: set[str] = set()
    for path in list(ROOT.glob("*.cpp")) + list(ROOT.glob("registration/*.cpp")) + list(
        ROOT.glob("ADec/*.cpp")
    ):
        text = path.read_text(encoding="utf-8", errors="replace")
        names.update(CL_OPT_RE.findall(text))
        names.update(CL_OPT_SPLIT_RE.findall(text))
    return names


def collect_pass_ids() -> set[str]:
    text = (ROOT / "include/llvm/Transforms/Obfuscator/PassIds.h").read_text(
        encoding="utf-8"
    )
    block = re.search(r"Ids\[\] = \{([^}]+)\}", text, re.S)
    if not block:
        raise SystemExit("PassIds.h: could not find canonical id table")
    return set(re.findall(r'"([^"]+)"', block.group(1)))


def check_docs(cl_opts: set[str], errors: list[str]) -> None:
    user = (ROOT / "docs/USER.md").read_text(encoding="utf-8")
    readme = (ROOT / "README.md").read_text(encoding="utf-8")

    documented = set()
    for flag in DOC_FLAG_RE.findall(user):
        if flag.startswith(RUNNER_PREFIXES):
            continue
        documented.add(flag.split("=", 1)[0])

    required = {
        "-enable-obfuscation",
        "-obf-default",
        "-obf-all",
        "-obf-exclude",
        "-obf-verbose",
        "-obf-verify",
        "-obf-seed",
        "-obf-report-dir",
        "-obf-report-json",
        "-obf-pipeline-ordering",
        "-obf-max-function-insts",
        "-obf-ir-budget-multiplier",
    }
    for flag in sorted(required):
        name = flag[1:]
        if name not in cl_opts:
            errors.append(f"required flag {flag} is not declared as cl::opt")
        if flag not in user and flag not in documented:
            errors.append(f"required flag {flag} is missing from docs/USER.md")

    for flag in sorted(documented):
        if not flag.startswith("-obf-") and flag not in {
            "-enable-obfuscation",
            "-adec-gadgets-file",
            "-adec-disable-builtin-gadgets",
            "-adec-clobbers-x86",
            "-adec-clobbers-aarch64",
            "-adec-techniques",
            "-adec-categories",
            "-adec-budget-split",
            "-adec-prefix",
            "-adec-randomize-consts",
        }:
            continue
        name = flag[1:]
        if flag in ABSENT_FLAGS:
            continue
        if name not in cl_opts:
            errors.append(f"docs/USER.md documents {flag} but no cl::opt declares it")

    if "llvm/utils/obfuscator" in user:
        errors.append("docs/USER.md still points at llvm/utils/obfuscator")
    if "blob/Archaic/" in readme:
        errors.append("README.md still links documentation at the Archaic branch")
    for missing in (
        "docs/PERFIS.md",
        "docs/CALLS.md",
        "docs/FUNCTION_PARTITIONING.md",
        "-obf-watermark",
    ):
        if missing in readme:
            errors.append(f"README.md mentions {missing}, which is not on this branch")


def check_python(errors: list[str]) -> None:
    for path in (ROOT / "utils").rglob("*.py"):
        try:
            py_compile.compile(str(path), doraise=True)
            ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        except Exception as exc:  # noqa: BLE001
            errors.append(f"python compile failed: {path.relative_to(ROOT)}: {exc}")


def check_workflows(errors: list[str]) -> None:
    try:
        import yaml
    except ImportError:
        errors.append("PyYAML is required to validate workflow files")
        return
    for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
        try:
            data = yaml.safe_load(path.read_text(encoding="utf-8"))
        except Exception as exc:  # noqa: BLE001
            errors.append(f"YAML parse failed: {path.name}: {exc}")
            continue
        if not isinstance(data, dict) or "jobs" not in data:
            errors.append(f"{path.name}: missing jobs mapping")
        if path.name == "build.yml":
            text = path.read_text(encoding="utf-8")
            if "Called by release.yml" in text:
                errors.append("build.yml still claims it is called by release.yml")


def check_pass_ids(errors: list[str]) -> None:
    ids = collect_pass_ids()
    for needed in (
        "mba",
        "bcf",
        "flattening",
        "split",
        "substitution",
        "strenc",
        "indbr",
        "icall",
        "indgv",
        "vm",
        "constenc",
        "fmerge",
        "adec",
        "shield",
        "vcall",
        "sdiff",
        "aes_stub",
    ):
        if needed not in ids:
            errors.append(f"PassIds.h missing canonical id {needed}")
    text = (ROOT / "include/llvm/Transforms/Obfuscator/PassIds.h").read_text(
        encoding="utf-8"
    )
    if 'S == "strenc_stub"' not in text:
        errors.append("PassIds.h does not alias strenc_stub")


def main() -> int:
    errors: list[str] = []
    cl_opts = collect_cl_opts()
    if "obf-default" not in cl_opts or "enable-obfuscation" not in cl_opts:
        errors.append(f"failed to collect cl::opt names: {sorted(cl_opts)}")
    check_docs(cl_opts, errors)
    check_python(errors)
    check_workflows(errors)
    check_pass_ids(errors)

    print(f"cl::opt flags found: {len(cl_opts)}")
    for name in sorted(cl_opts):
        print(f"  -{name}")

    if errors:
        print("\nAUDIT FAILURES:")
        for err in errors:
            print(f"  - {err}")
        return 1
    print("\nrepo audit checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
