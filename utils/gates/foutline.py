"""Function outlining IR gates."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("foutline")
def foutline(ir: str) -> Optional[str]:
    if ".foutline." not in ir:
        return "no outlined helper function was emitted"
    if not re.search(r"\\bcall\\b[^\\n]*@[^ \\n]*\\.foutline\\.", ir):
        return "outlined scalar helper call not found"
    return None
