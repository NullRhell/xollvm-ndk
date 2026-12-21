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
        symbol = f"@.vtable.enc.{callee}"
        definitions = re.findall(
            rf"^@\\.vtable\\.enc\\.{callee}\\s*=",
            obf_ir, re.MULTILINE)
        if len(definitions) != 1:
            return f"expected one shared encrypted table for {callee}; got {len(definitions)}"
        for name, body in callers.items():
            if symbol not in body:
                return f"{name} does not reference shared table {symbol}"
    return None
