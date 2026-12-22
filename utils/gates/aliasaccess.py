"""IR gate for local alloca pointer-alias rewriting."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("aliasaccess")
def aliasaccess(ir: str) -> Optional[str]:
    if not re.search(r"alloca\s+ptr", ir):
        return "expected an alias-slot alloca of opaque pointer type"
    if not re.search(r"load\s+volatile\s+ptr,\s+ptr\s+%[^,]*alias\.slot", ir):
        return "expected a volatile pointer load through the generated alias slot"
    if not re.search(r"store\s+volatile\s+ptr\s+%[^,]+,\s+ptr\s+%[^,]*alias\.slot", ir):
        return "expected a volatile pointer store into the generated alias slot"
    return None
