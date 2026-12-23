#!/usr/bin/env python3
"""Standalone audit checks that do not require a built LLVM toolchain.

Validates Archaic sources for:
  * every llvm::cl::opt name declared in the obfuscator
  * USER.md / README.md references to those flags
  * workflow YAML parses
  * Python test modules compile
  * documented pass IDs exist in PassIds.h
  * strenc skipfmt/encfmt and independent indirect-pass sources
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
CL_OPT_SPLIT_RE = re.compile(
    r'cl::opt<[^>]+>[^(]*\(\s*\n\s*"([^"]+)"',
    re.MULTILINE,
)

DOC_FLAG_RE = re.compile(r"`(-{1,2}[A-Za-z0-9][A-Za-z0-9_-]*)")

# Mentioned only together with an explicit "not implemented" note.
ABSENT_FLAGS = {
    "-obf-strip-debug",
    "-obf-debug-synthetic",
}

RUNNER_PREFIXES = ("--",)

ADEC_FLAGS = {
    "-adec-gadgets-file",
    "-adec-disable-builtin-gadgets",
    "-adec-clobbers-x86",
    "-adec-clobbers-aarch64",
    "-adec-techniques",
    "-adec-categories",
    "-adec-budget-split",
    "-adec-prefix",
    "-adec-randomize-consts",
}


def collect_cl_opts() -> set[str]:
    names: set[str] = set()
    sources = (
        list(ROOT.glob("*.cpp"))
        + list(ROOT.glob("registration/*.cpp"))
        + list(ROOT.glob("ADec/*.cpp"))
    )
    for path in sources:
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
        "-obf-include",
        "-obf-jni-entry",
        "-obf-verbose",
        "-obf-verify",
        "-obf-seed",
        "-obf-watermark",
        "-obf-export-stub",
        "-obf-report-dir",
        "-obf-report-json",
        "-obf-pipeline-ordering",
        "-obf-max-function-insts",
        "-obf-ir-budget-multiplier",
        "-obf-seed-manifest",
    }
    for flag in sorted(required):
        name = flag[1:]
        if name not in cl_opts:
            errors.append(f"required flag {flag} is not declared as cl::opt")
        if flag not in user and flag not in documented:
            errors.append(f"required flag {flag} is missing from docs/USER.md")

    for flag in sorted(documented):
        if not flag.startswith("-obf-") and flag not in ADEC_FLAGS | {
            "-enable-obfuscation",
        }:
            continue
        name = flag[1:]
        if flag in ABSENT_FLAGS:
            if "not implemented" not in user:
                errors.append(
                    f"docs/USER.md mentions absent flag {flag} without a "
                    "'not implemented' note"
                )
            continue
        if name not in cl_opts:
            errors.append(f"docs/USER.md documents {flag} but no cl::opt declares it")

    for rel in ("docs/USER.md", "docs/TESTS.md", "docs/DEV.md"):
        text = (ROOT / rel).read_text(encoding="utf-8")
        if "llvm/utils/obfuscator" in text:
            errors.append(f"{rel} still points at llvm/utils/obfuscator")
    if "-obf-seed-manifest=<path>" in user:
        errors.append("docs/USER.md still documents -obf-seed-manifest as a path")
    if "Não existe uma flag `-obf-watermark`" in user:
        errors.append("docs/USER.md still claims -obf-watermark does not exist")
    if user.count("### strenc") != 1:
        errors.append("docs/USER.md has a duplicated strenc section")
    if "blob/Archaic/" not in readme:
        errors.append("README.md should link documentation at the Archaic branch")
    if "llvmorg-21.1.8" not in readme:
        errors.append("README.md does not name LLVM llvmorg-21.1.8")
    if "r30" not in readme:
        errors.append("README.md does not name Android NDK r30")
    if "skipfmt" not in user or "encfmt" not in user:
        errors.append("docs/USER.md does not document strenc skipfmt/encfmt")
    if "mode=stack" not in user or "zeroize" not in user:
        errors.append("docs/USER.md does not document strenc mode/zeroize")
    if "mba_state" not in user or "dispatchers" not in user:
        errors.append("docs/USER.md does not document flattening dispatchers/mba_state")
    if "### cmpobf" not in user:
        errors.append("docs/USER.md is missing the cmpobf section")
    if "### rodatasplit" not in user or "### varsplit" not in user:
        errors.append("docs/USER.md is missing rodatasplit/varsplit sections")
    if "### stackobf" not in user:
        errors.append("docs/USER.md is missing the stackobf section")


def check_python(errors: list[str]) -> None:
    for path in (ROOT / "utils").rglob("*.py"):
        try:
            py_compile.compile(str(path), doraise=True)
            ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        except Exception as exc:  # noqa: BLE001
            errors.append(f"python compile failed: {path.relative_to(ROOT)}: {exc}")


def _load_workflow_yaml(text: str):
    try:
        import yaml
    except ImportError:
        # Keep the audit usable on runners without PyYAML: require a jobs map
        # and rely on GitHub to parse the workflow itself.
        if not re.search(r"(?m)^jobs:\s*$", text):
            raise ValueError("missing jobs mapping")
        return {"jobs": True}
    return yaml.safe_load(text)


def check_workflows(errors: list[str]) -> None:
    for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
        try:
            data = _load_workflow_yaml(path.read_text(encoding="utf-8"))
        except Exception as exc:  # noqa: BLE001
            errors.append(f"YAML parse failed: {path.name}: {exc}")
            continue
        if not isinstance(data, dict) or "jobs" not in data:
            errors.append(f"{path.name}: missing jobs mapping")

    harness = (ROOT / ".github/workflows/00-ci-validate-harness.yml").read_text(
        encoding="utf-8"
    )
    if "branches:\n      - Archaic" not in harness and "- Archaic" not in harness:
        errors.append("00-ci-validate-harness.yml does not target Archaic")
    if re.search(r"pull_request:\s*\n\s*branches:\s*\n\s*- main\b", harness):
        errors.append("00-ci-validate-harness.yml still runs pull_request against main")
    if "utils/test_repo_audit.py" not in harness:
        errors.append("00-ci-validate-harness.yml does not run utils/test_repo_audit.py")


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
        "fw",
        "fpart",
        "foutline",
        "shuffle",
        "structaccess",
        "aliasaccess",
        "bbdup",
        "watermark",
        "stub",
        "outline",
        "bogusfuncs",
        "cmpobf",
        "rodatasplit",
        "varsplit",
        "dataobf",
        "stackobf",
    ):
        if needed not in ids:
            errors.append(f"PassIds.h missing canonical id {needed}")
    text = (ROOT / "include/llvm/Transforms/Obfuscator/PassIds.h").read_text(
        encoding="utf-8"
    )
    if 'S == "strenc_stub"' not in text:
        errors.append("PassIds.h does not alias strenc_stub")
    if 'S == "fw"' not in text:
        errors.append("PassIds.h does not declare fw")


def check_strenc_and_indirect(errors: list[str]) -> None:
    cfg = (ROOT / "ObfuscationConfig.cpp").read_text(encoding="utf-8")
    se = (ROOT / "StringEncryption.cpp").read_text(encoding="utf-8")
    if '{"skipfmt", "skipformat"}' not in cfg:
        errors.append("strenc parser does not accept skipfmt/skipformat")
    if '{"encfmt", "encryptformat"}' not in cfg:
        errors.append("strenc parser does not accept encfmt/encryptformat")
    if "containsPrintfFormatSpecifier" not in se:
        errors.append("StringEncryption.cpp does not recognize printf directives")
    if 'S.find(\'%\')' in se or 'contains("%")' in se:
        errors.append("StringEncryption.cpp still appears to skip every '%' string")

    for name in ("IndirectBranch.cpp", "IndirectCall.cpp", "IndirectGlobal.cpp"):
        text = (ROOT / name).read_text(encoding="utf-8")
        if "EncryptedPtrTable" in text:
            errors.append(f"{name} still references EncryptedPtrTable")

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    if "EncryptedPtrTable" in cmake:
        errors.append("CMakeLists.txt still lists EncryptedPtrTable")

    notes = (ROOT / ".github/RELEASE_NOTES_v0.3.md").read_text(encoding="utf-8")
    if "mode=dual" in notes or "mode=polymorphic" in notes or "mode=percallsite" in notes:
        errors.append("RELEASE_NOTES_v0.3.md still documents retired icall modes")


def check_alias_parsers(errors: list[str]) -> None:
    cfg = (ROOT / "ObfuscationConfig.cpp").read_text(encoding="utf-8")
    if 'pc.params.count("max")' not in cfg:
        errors.append("annotation parser does not honor documented max aliases")
    if 'pc.params.count("n")' not in cfg:
        errors.append("split parser does not honor documented n alias")
    if 'P.count("sites")' not in cfg and 'pc.params.count("sites")' not in cfg:
        errors.append("annotation parser does not honor documented sites aliases")


def main() -> int:
    errors: list[str] = []
    cl_opts = collect_cl_opts()
    expected = {
        "obf-default",
        "obf-all",
        "obf-exclude",
        "obf-include",
        "obf-jni-entry",
        "enable-obfuscation",
        "obf-watermark",
        "obf-export-stub",
        "obf-seed-manifest",
        "obf-debug",
        "obf-metrics-function",
    }
    missing = sorted(expected - cl_opts)
    if missing:
        errors.append(f"failed to collect cl::opt names: missing {missing}")
    check_docs(cl_opts, errors)
    check_python(errors)
    check_workflows(errors)
    check_pass_ids(errors)
    check_strenc_and_indirect(errors)
    check_alias_parsers(errors)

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
