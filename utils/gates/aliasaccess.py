"""IR gate for local alloca pointer-alias rewriting."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("aliasaccess")
def aliasaccess(ir: str) -> Optional[str]:
    if not re.search(r"alloca\s+ptr", ir):
        return "expected an alias-slot alloca of opaque pointer type"
    if not re.search(r"load\s+ptr,\s+ptr\s+%[^,]*alias\.slot", ir):
        return "expected a pointer load through the generated alias slot"
    return None
