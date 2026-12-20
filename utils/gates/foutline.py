"""Function outlining IR gates."""

from __future__ import annotations

from typing import Optional

from . import register


@register("foutline")
def foutline(ir: str) -> Optional[str]:
    if ".foutline." not in ir:
        return "no outlined helper function was emitted"
    if "call i32" not in ir:
        return "outlined scalar helper call not found"
    return None
