"""IR gates for indbr, icall and indgv."""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


def _body(ir: str, fn: str = "obf_target") -> str:
    return extract_fn_body(ir, fn) or ""


def _icall_elf_target(ir: str) -> bool:
    match = re.search(r'target triple = "([^"]+)"', ir)
    if not match:
        return True
    triple = match.group(1).lower()
    return any(token in triple for token in (
        "linux", "android", "freebsd", "netbsd", "openbsd", "solaris", "elf"
    ))


def _icall_has_table(ir: str) -> bool:
    return bool(re.search(r"@\.obf\.icall\.t\.[0-9A-Fa-f]+", ir))


def _icall_has_legacy_cells(ir: str) -> bool:
    return bool(re.search(r'@["]?\.k\.[^=]*= private constant i64', ir) or
                re.search(r'@["]?\.x\.[^=]*= private constant i64', ir) or
                re.search(r'@["]?\.y\.[^=]*= private constant i64', ir))


def _icall_indirect_body(body: str) -> bool:
    return ("%icall.target" in body or "icall.target" in body) and (
        "inttoptr" in body
    )


@register("indbr_transformed", needs="ir")
def indbr_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "indirectbr" not in body:
        return "obf_target has no indirectbr"
    if "blockaddress" in body:
        return "indbr materialized blockaddress inside obf_target"
    if "__obf_indbr_" in obf_ir:
        return "indbr unexpectedly emitted a legacy global table"
    elf = _icall_elf_target(obf_ir)
    if elf:
        if not re.search(r"@\.obf\.indbr\.t\.[0-9A-Fa-f]+", obf_ir):
            return "indbr PIC relative table is missing"
        if "load volatile i64" not in body:
            return "indbr relative-table decode is missing a volatile load"
        if "ptrtoint" not in body or "@obf_target" not in body:
            return "indbr decode does not anchor on the enclosing function"
        if "blockaddress(@obf_target" not in obf_ir:
            return "indbr table initializer is missing intra-function blockaddress offsets"
        return None
    for marker in ("blockaddress", "alloca i64", "store volatile i64",
                   "load volatile i64", "xor i64"):
        if marker not in body:
            return f"indbr stack-cell decode is missing {marker}"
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
        return None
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
    if not _icall_has_table(obf_ir):
        return "shared encoded icall table is missing"
    if _icall_has_legacy_cells(obf_ir):
        return "legacy per-callsite .x/.y/.k scalar cells are still present"
    if not _icall_indirect_body(body):
        return "callsite was not rewritten to an indirect icall.target"
    if "load volatile i64" not in body and "load volatile i64" not in obf_ir:
        return "volatile table/key loads are missing"
    if "EncryptedPtrTable" in obf_ir or ".guard" in obf_ir:
        return "legacy pointer-table/guard backend leaked into icall"
    return None


@register("icall_runtime_mask", needs="ir")
def icall_runtime_mask(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    if not _icall_has_table(obf_ir):
        return "runtime-masked icall table is missing"
    if not re.search(r"@\.obf\.icall\.m\.[0-9A-Fa-f]+", obf_ir):
        return "runtime mask global is missing"
    if not re.search(r"@\.obf\.icall\.ctor\.[0-9A-Fa-f]+", obf_ir):
        return "icall .init_array constructor is missing"
    if "llvm.global_ctors" not in obf_ir and "@llvm.global_ctors" not in obf_ir:
        return "constructor was not registered in llvm.global_ctors"
    if re.search(r"@\.obf\.icall\.t\.[0-9A-Fa-f]+ = .*constant \[", obf_ir):
        return "runtime-masked table must be writable, not a constant initializer"
    return icall_transformed(obf_ir)


@register("icall_level3_dispatch", needs="ir")
def icall_level3_dispatch(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    err = icall_runtime_mask(obf_ir)
    if err:
        return err
    if not re.search(r"@\.obf\.icall\.dispatch\.[0-9A-Fa-f]+", obf_ir):
        return "level=3 dispatcher helper is missing"
    if not re.search(r"@\.obf\.icall\.i\.[0-9A-Fa-f]+", obf_ir):
        return "level=3 secondary index table is missing"
    body = _body(obf_ir)
    if "icall.disp" not in body and "@.obf.icall.dispatch." not in body:
        return "level=3 callsite does not invoke the dispatcher"
    return None


@register("icall_external_include", needs="ir")
def icall_external_include(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@atoi\b", body):
        return "external=include should indirect the @atoi call"
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf should remain direct"
    if not re.search(r"@\.obf\.icall\.ctor\.[0-9A-Fa-f]+", obf_ir):
        return "external=include requires a runtime constructor"
    ctor = re.search(
        r"define private [^\n]*@\.obf\.icall\.ctor\.[^\n]*\{.*?^\}",
        obf_ir, re.MULTILINE | re.DOTALL)
    if not ctor or "ptrtoint" not in ctor.group(0):
        return "constructor does not materialize runtime function addresses"
    raw_has_atoi = bool(re.search(
        r"@\.obf\.icall\.raw\.[0-9A-Fa-f]+ = private constant .*@atoi",
        obf_ir))
    if "@atoi" not in (ctor.group(0) if ctor else "") and not raw_has_atoi:
        return "constructor does not take the runtime address of @atoi"
    return None


@register("icall_no_plaintext_cells", needs="ir")
def icall_no_plaintext_cells(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    if _icall_has_legacy_cells(obf_ir):
        return "plaintext per-callsite key/address cells are present"
    if re.search(r"@\.obf\.icall\.t\.[^=]*= private constant \[\d+ x i64\] \[[^\]]*ptrtoint",
                 obf_ir):
        return "table initializer still contains raw ptrtoint function pointers"
    return None


@register("icall_per_function_isolation", needs="ir")
def icall_per_function_isolation(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    primary = _body(obf_ir, "obf_target")
    secondary = _body(obf_ir, "obf_target_secondary")
    if not primary or not secondary:
        return "both annotated callers must remain defined"
    tables = re.findall(r"@\.obf\.icall\.t\.[0-9A-Fa-f]+", obf_ir)
    if len(set(tables)) < 2:
        return "scope=function should emit an independent table per caller"
    for body in (primary, secondary):
        if re.search(r"call\b[^\n]*@callee_[ab]\b", body):
            return "a direct internal call survived in one caller"
        if not _icall_indirect_body(body):
            return "a caller is missing an indirect icall.target rewrite"
    return None


@register("icall_loop_skip", needs="ir")
def icall_loop_skip(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    body = _body(obf_ir)
    if re.search(r"call\b[^\n]*@outside_target\b", body):
        return "call outside the loop should have been converted"
    if not re.search(r"call\b[^\n]*@loop_target\b", body):
        return "call inside the loop should remain direct with loops=skip"
    return None


@register("icall_loop_include", needs="ir")
def icall_loop_include(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    body = _body(obf_ir)
    for callee in ("outside_target", "loop_target"):
        if re.search(rf"call\b[^\n]*@{callee}\b", body):
            return f"direct @{callee} call survived with loops=include"
    return None


@register("icall_abi_invoke", needs="ir")
def icall_abi_invoke(obf_ir: str) -> Optional[str]:
    if not _icall_elf_target(obf_ir):
        return None
    body = _body(obf_ir)
    if not body:
        # C++ mangling fallback: locate a define that still contains the
        # original annotated helper calls / invoke.
        match = re.search(
            r"^define\b[^\n]*@(?P<name>[^\s(]+)\b[^\n]*\{",
            obf_ir, re.MULTILINE)
        names = re.findall(r"^define\b[^\n]*@(?P<name>[^\s(]*obf_target[^\s(]*)\(",
                           obf_ir, re.MULTILINE)
        if not names:
            return "C++ ABI test caller body missing"
        body = _body(obf_ir, names[0].strip('"'))
        if not body:
            return "C++ ABI test caller body missing"
    if re.search(r"invoke\b[^\n]*@may_throw\b", body) or re.search(
            r"invoke\b[^\n]*@_Z9may_throwi\b", body):
        return "direct invoke to may_throw survived"
    if "invoke" not in body or "icall.target" not in body:
        return "invoke was not converted to an indirect called operand"
    if "load volatile i64" not in body and "icall.disp" not in body:
        return "invoke is missing table decode or dispatcher lookup"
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
    if "@g_volatile" not in obf_ir and "@g_atomic" not in obf_ir:
        # names may still appear in resolver bodies
        pass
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
    if _icall_elf_target(obf_ir) and not _icall_indirect_body(body):
        missing.append("icall")
    if not re.search(r"@\.obf\.indgv\.", obf_ir):
        missing.append("indgv")
    if missing:
        return "combo IR missing: " + ", ".join(missing)
    if "EncryptedPtrTable" in obf_ir:
        return "legacy EncryptedPtrTable reference found"
    return None
