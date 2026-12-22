"""IR gates for the independent no-table indbr, icall and indgv passes."""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


def _body(ir: str, fn: str = "obf_target") -> str:
    return extract_fn_body(ir, fn) or ""


def _private_scalar_cells(ir: str) -> list[str]:
    return [
        line for line in ir.splitlines()
        if re.search(r"= private constant i64 ", line)
    ]


def _icall_elf_target(ir: str) -> bool:
    match = re.search(r'target triple = "([^"]+)"', ir)
    if not match:
        return True
    triple = match.group(1).lower()
    return any(token in triple for token in (
        "linux", "android", "freebsd", "netbsd", "openbsd", "solaris", "elf"
    ))


@register("indbr_transformed", needs="ir")
def indbr_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "indirectbr" not in body:
        return "obf_target has no indirectbr"
    for marker in ("blockaddress", "alloca i64", "store volatile i64",
                   "load volatile i64", "xor i64"):
        if marker not in body:
            return f"indbr stack-cell decode is missing {marker}"
    if "__obf_indbr_" in obf_ir:
        return "indbr unexpectedly emitted a legacy global table"
    if ".obf.indbr." in obf_ir and ".obf.indbr.rtmask" not in obf_ir:
        return "indbr unexpectedly emitted a global table or runtime initializer"
    return None


@register("indbr_scope_rejected", needs="ir")
def indbr_scope_rejected(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "indirectbr" in body:
        return "indbr transformed despite unsupported scope=module"
    return None


@register("icall_transformed", needs="ir")
def icall_transformed(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None  # Relative scalar cells are intentionally ELF-only.
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    for callee in ("callee_a", "callee_b"):
        if re.search(rf"call\b[^\n]*@{callee}\b", body):
            return f"direct @{callee} call survived"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi should remain direct"
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf should remain direct"
    if len(_private_scalar_cells(obf_ir)) < 3:
        return "per-callsite address/key scalar i64 cells are missing"
    if not re.search(
        r'@["]?\.k\.[^=]*= private constant i64 [^,\n]+, section "\.rodata"',
        obf_ir,
    ):
        return "per-callsite 64-bit target key is not stored in .rodata"
    if body.count("load volatile i64") < 6 or body.count("inttoptr i64") < 2:
        return "two-layer relative decode or read-only key load is incomplete"
    if "EncryptedPtrTable" in obf_ir or ".guard" in obf_ir:
        return "legacy pointer-table/guard backend leaked into icall"
    return None


@register("icall_per_function_isolation", needs="ir")
def icall_per_function_isolation(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None  # Relative scalar cells are intentionally ELF-only.
    primary = _body(obf_ir, "obf_target")
    secondary = _body(obf_ir, "obf_target_secondary")
    if not primary or not secondary:
        return "both annotated callers must remain defined"
    if len(_private_scalar_cells(obf_ir)) < 4:
        return "expected independent scalar cells for all callsites in both functions"
    for body in (primary, secondary):
        if re.search(r"call\b[^\n]*@callee_[ab]\b", body):
            return "a direct internal call survived in one caller"
        if body.count("load volatile i64") < 3 or body.count("inttoptr i64") < 1:
            return "a caller is missing an address layer or its .rodata target-key load"
    return None


@register("icall_loop_skip", needs="ir")
def icall_loop_skip(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None  # Relative scalar cells are intentionally ELF-only.
    body = _body(obf_ir)
    if re.search(r"call\b[^\n]*@outside_target\b", body):
        return "call outside the loop should have been converted"
    if not re.search(r"call\b[^\n]*@loop_target\b", body):
        return "call inside the loop should remain direct with loops=skip"
    return None


@register("icall_loop_include", needs="ir")
def icall_loop_include(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None  # Relative scalar cells are intentionally ELF-only.
    body = _body(obf_ir)
    for callee in ("outside_target", "loop_target"):
        if re.search(rf"call\b[^\n]*@{callee}\b", body):
            return f"direct @{callee} call survived with loops=include"
    return None


@register("icall_abi_invoke", needs="ir")
def icall_abi_invoke(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None  # Relative scalar cells are intentionally ELF-only.
    body = _body(obf_ir)
    if not body:
        return "C++ ABI test caller body missing"
    if re.search(r"invoke\b[^\n]*@may_throw\b", body):
        return "direct invoke to @may_throw survived"
    if not re.search(r"invoke\b[^\n]*%icall\.target", body):
        return "invoke was not converted to an indirect called operand"
    if body.count("load volatile i64") < 3:
        return "invoke is missing an address layer or its .rodata target-key load"
    for attr in ("sret(", "byval(", "signext", "zeroext"):
        if attr not in obf_ir:
            return f"ABI regression fixture did not emit expected attribute {attr}"
    if "landingpad" not in body and "catchswitch" not in body:
        return "C++ exception landing/catch structure missing"
    return None


@register("indgv_transformed", needs="ir")
def indgv_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    for global_name in ("g_scalar", "g_arr", "g_msg"):
        if f"@{global_name}" in body:
            return f"direct @{global_name} reference survived"
    if "@g_tls" not in body:
        return "TLS @g_tls must remain direct"
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        return "shuffled indgv pointer/encoded table missing"
    if "load volatile" not in body or "inttoptr" not in body:
        return "indgv table load/decode is missing"
    if "__obf_indgv_resolve" in obf_ir or "switch i32" in body:
        return "legacy per-function switch resolver is still present"
    return None


@register("indgv_nested_constexpr", needs="ir")
def indgv_nested_constexpr(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "@g_constexpr" in body:
        return "direct @g_constexpr reference survived nested ConstantExpr rewrite"
    if "ptrtoint" not in body or "getelementptr" not in body:
        return "nested ptrtoint/GEP expression was not materialized into instructions"
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        return "indgv table for nested ConstantExpr is missing"
    return None


@register("indgv_phi_incoming", needs="ir")
@register("indgv_conditional_pointer", needs="ir")
def indgv_conditional_pointer(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "@g_phi_a" in body or "@g_phi_b" in body:
        return "direct global address survived in conditional pointer selection"
    if "select i1" not in body and "phi ptr" not in body:
        return "fixture did not produce a conditional pointer selection"
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        return "indgv table for conditional pointer selection is missing"
    return None


@register("indgv_atomic_volatile", needs="ir")
def indgv_atomic_volatile(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "@g_volatile" in body or "@g_atomic" in body:
        return "direct volatile/atomic global reference survived"
    if "@g_tls" not in body:
        return "TLS must remain direct"
    if "atomicrmw" not in body or "volatile" not in body:
        return "atomic/volatile memory semantics were lost"
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        return "indgv shuffled table missing"
    if ".guard" in obf_ir or "EncryptedPtrTable" in obf_ir:
        return "legacy table/guard backend unexpectedly present"
    return None


@register("indirect_combo_markers", needs="ir")
def indirect_combo_markers(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    missing = []
    if "indirectbr" not in body:
        missing.append("indbr")
    if _icall_elf_target(obf_ir) and (
        "load volatile i64" not in body or "inttoptr i64" not in body
    ):
        missing.append("icall")
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        missing.append("indgv")
    if missing:
        return "combo IR missing: " + ", ".join(missing)
    if "EncryptedPtrTable" in obf_ir:
        return "legacy EncryptedPtrTable reference found"
    return None
