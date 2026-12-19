"""IR gates for indbr, icall, and indgv.

The passes are PIC-safe only when the address table is a zeroinitializer
(no static pointer relocations). blockaddress / function / global addresses
are materialized in the runtime initializer, not in the table's initializer.
"""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


def _global_line(ir: str, marker: str) -> Optional[str]:
    for line in ir.splitlines():
        if marker in line and "global" in line and "=" in line:
            return line
    return None


def _body(ir: str, fn: str = "obf_target") -> str:
    body = extract_fn_body(ir, fn)
    return body or ""


@register("indbr_transformed", needs="ir")
def indbr_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "indirectbr" not in body:
        return "obf_target has no indirectbr — indbr did not rewrite branches"
    line = _global_line(obf_ir, ".obf.indbr.")
    if line is None:
        return "missing .obf.indbr.* address table global"
    if "zeroinitializer" not in line:
        return f"indbr table is not a zeroinitializer (would need relocations): {line.strip()}"
    if "blockaddress" in line:
        return "indbr table initializer contains blockaddress (static relocation)"
    if "blockaddress" not in obf_ir:
        return "indbr never materialized a blockaddress in the initializer function"
    if "__obf_indbr_" not in obf_ir:
        return "missing __obf_indbr_* runtime initializer"
    return None


@register("icall_transformed", needs="ir")
def icall_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@callee_a\b", body):
        return "direct call to @callee_a survived in obf_target"
    if re.search(r"call\b[^\n]*@callee_b\b", body):
        return "direct call to @callee_b survived in obf_target"
    if re.search(r"call\b[^\n]*@atoi\b", body):
        return "direct call to external @atoi survived in obf_target"
    # vararg must stay a direct call.
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf was rewritten or dropped; icall should have left it direct"
    line = _global_line(obf_ir, ".obf.icall.")
    if line is None:
        return "missing .obf.icall.* function-pointer table"
    if "zeroinitializer" not in line:
        return f"icall table is not a zeroinitializer: {line.strip()}"
    if "@callee_a" not in obf_ir and "@atoi" not in obf_ir:
        return "icall initializer does not reference the original callees"
    if ".guard" not in obf_ir:
        return "missing EncryptedPtrTable initialization guard"
    if "cmpxchg" not in obf_ir:
        return "initializer has no atomic claim operation"
    if "load atomic" not in obf_ir:
        return "initializer has no acquire load for the ready/wait state"
    if "store atomic" not in obf_ir:
        return "initializer has no release publication store"
    return None


@register("indgv_transformed", needs="ir")
def indgv_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "@g_scalar" in body:
        return "direct @g_scalar reference survived in obf_target"
    if "@g_arr" in body:
        return "direct @g_arr reference survived in obf_target"
    if "@g_tls" not in body:
        return "thread-local @g_tls was rewritten; indgv must leave TLS direct"
    line = _global_line(obf_ir, ".obf.indgv.")
    if line is None:
        return "missing .obf.indgv.* global-address table"
    if "zeroinitializer" not in line:
        return f"indgv table is not a zeroinitializer: {line.strip()}"
    if "@g_scalar" not in obf_ir:
        return "indgv initializer does not take the address of @g_scalar"
    return None



@register("indgv_atomic_volatile", needs="ir")
def indgv_atomic_volatile(obf_ir: str) -> Optional[str]:
    """Atomic and volatile accesses must keep their memory semantics."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "@g_volatile" in body:
        return "direct @g_volatile reference survived in obf_target"
    if "@g_atomic" in body:
        return "direct @g_atomic reference survived in obf_target"
    if "@g_tls" not in body:
        return "thread-local @g_tls was rewritten; TLS must remain direct"
    if "atomicrmw" not in body:
        return "atomic read-modify-write operation is missing"
    if "volatile" not in body:
        return "volatile memory access marker is missing"
    if ".obf.indgv." not in obf_ir:
        return "missing encrypted indgv address table"
    if ".guard" not in obf_ir or "cmpxchg" not in obf_ir:
        return "indgv table is missing its atomic initialization guard"
    return None

@register("indirect_combo_markers", needs="ir")
def indirect_combo_markers(obf_ir: str) -> Optional[str]:
    """Combo with mba/bcf/flattening/strenc still emits all three tables
    and passes the verifier (the runner fails the opt invocation otherwise)."""
    missing = []
    if ".obf.indbr." not in obf_ir and "indirectbr" not in obf_ir:
        missing.append("indbr")
    if ".obf.icall." not in obf_ir:
        missing.append("icall")
    if ".obf.indgv." not in obf_ir:
        missing.append("indgv")
    if missing:
        return "combo IR missing markers for: " + ", ".join(missing)
    for marker in (".obf.indbr.", ".obf.icall.", ".obf.indgv."):
        line = _global_line(obf_ir, marker)
        if line and "zeroinitializer" not in line:
            return f"{marker} table is not a zeroinitializer: {line.strip()}"
    return None
