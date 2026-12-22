"""IR regression gates for virtualized direct calls."""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


@register("vcall_shared_enctable", needs="ir")
def vcall_shared_enctable(obf_ir: str) -> Optional[str]:
    """Both callers must decode the same per-callee encrypted tables."""
    callers = {
        name: extract_fn_body(obf_ir, name) or ""
        for name in ("obf_target", "obf_target_secondary")
    }
    for name, body in callers.items():
        if not body:
            return f"{name} body missing"
        if "load volatile i64" not in body or "xor i64" not in body:
            return f"{name} is missing encrypted vtable load/decode"

    for callee in ("callee_a", "callee_b"):
        named = re.findall(
            rf"^@\.vtable\.enc\.{callee}\s*=",
            obf_ir, re.MULTILINE)
        opaque = re.findall(r"^@\.vte\.[0-9a-f]{32}\s*=", obf_ir, re.MULTILINE)
        if len(named) != 1 and len(opaque) < 2:
            return (f"expected one shared encrypted table for {callee}; "
                    f"named={len(named)} opaque={len(opaque)}")
        if named:
            symbol = f"@.vtable.enc.{callee}"
            for name, body in callers.items():
                if symbol not in body:
                    return f"{name} does not reference shared table {symbol}"
        else:
            for name, body in callers.items():
                if "@.vte." not in body:
                    return f"{name} does not reference a shared opaque encrypted table"
    return None
@register("vcall_nonmerged_flags", needs="ir")
def vcall_nonmerged_flags(obf_ir: str) -> Optional[str]:
    """Opaque names and decoy slots must work without mergeVTables."""
    table_defs = re.findall(r"^@\.vt\.[0-9a-f]{32}\s*=", obf_ir, re.MULTILINE)
    if len(table_defs) < 2:
        return f"expected opaque per-callee vtables; found {len(table_defs)}"
    if "@.vtable.callee_a" in obf_ir or "@.vtable.callee_b" in obf_ir:
        return "plaintext callee names leaked into vtable globals"

    for callee in ("callee_a", "callee_b"):
        decoys = re.findall(
            rf"^define [^\n]*@__vcall_decoy\.{callee}\.\d+\(",
            obf_ir, re.MULTILINE)
        if not 2 <= len(decoys) <= 3:
            return f"{callee}: expected 2..3 decoy thunks, got {len(decoys)}"
    return None
@register("vcall_merge_flags", needs="ir")
def vcall_merge_flags(obf_ir: str) -> Optional[str]:
    """Case-insensitive merge flag and explicit false booleans are honored."""
    if not re.search(r"^@\.vtable\.merged\.[0-9a-f]{32}[^=]*=.*\[(16|24|32) x ptr\]", obf_ir, re.MULTILINE):
        return "mergeVTABLES=true did not produce one merged pointer table"
    if "@.vtable.callee_a" in obf_ir or "@.vtable.callee_b" in obf_ir:
        return "merge flag was ignored; per-callee tables remain"
    if "__vcall_decoy." in obf_ir:
        return "decoys=false was not honored"
    return None

@register("vcall_encrypted_opaque_decoys", needs="ir")
def vcall_encrypted_opaque_decoys(obf_ir: str) -> Optional[str]:
    """Encrypted non-merged tables must honor opaque names and decoys."""
    tables = re.findall(r"^@\.vte\.[0-9a-f]{32}\s*=", obf_ir, re.MULTILINE)
    if len(tables) < 2:
        return f"expected opaque encrypted tables; found {len(tables)}"
    for callee in ("callee_a", "callee_b"):
        if f"@.vtable.enc.{callee}" in obf_ir:
            return f"plaintext encrypted-table name leaked for {callee}"
        decoys = re.findall(
            rf"^define [^\n]*@__vcall_decoy\.{callee}\.\d+\(",
            obf_ir, re.MULTILINE)
        if not 2 <= len(decoys) <= 3:
            return f"{callee}: expected 2..3 encrypted-table decoys, got {len(decoys)}"
    for caller in ("obf_target", "obf_target_secondary"):
        body = extract_fn_body(obf_ir, caller) or ""
        if "load volatile i64" not in body or "xor i64" not in body or "@.vte." not in body:
            return f"{caller} is missing encrypted opaque table decoding"
    return None
