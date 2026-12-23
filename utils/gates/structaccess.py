"""IR gate for the conservative struct-field access rewrite."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("structaccess")
def structaccess(ir: str) -> Optional[str]:
    rewritten = len(re.findall(r"getelementptr(?: inbounds)? i8,", ir))
    rewritten += len(re.findall(r"inttoptr i64 .+ to ptr", ir))
    if rewritten == 0:
        return "expected at least one opaque byte-offset rewrite from structaccess"
    if re.search(r"getelementptr(?: inbounds)? i8, ptr [^,]+, i64 48\b", ir):
        return "structaccess left a plain JNI/vtable byte offset 48"
    if re.search(r"add i64 48,", ir) or re.search(r"add i64 %[^,]+, 48\b", ir):
        return "structaccess left a foldable +48 immediate"
    return None
