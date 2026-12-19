"""IR gate for the conservative struct-field access rewrite."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("structaccess")
def structaccess(ir: str) -> Optional[str]:
    rewritten = len(re.findall(r"getelementptr inbounds i8,", ir))
    if rewritten == 0:
        return "expected at least one inbounds byte-offset GEP from structaccess"
    return None
