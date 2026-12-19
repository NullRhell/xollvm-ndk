"""IR gate for conservative basic-block duplication."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("bbdup")
def bbdup(ir: str) -> Optional[str]:
    if not re.search(r"^[\w.$-]*bbdup[\w.$-]*:", ir, re.MULTILINE):
        return "expected a cloned basic block with the .bbdup suffix"
    return None
