"""MBA / opaque-predicate IR gates."""

from __future__ import annotations

import re
from typing import Optional

from . import register


@register("mba_advanced")
def mba_advanced(ir: str) -> Optional[str]:
    mul  = len(re.findall(r"\bmul i32\b", ir))
    urem = len(re.findall(r"\burem i32\b", ir))
    ops  = sum(len(re.findall(rf"\b{op} i32\b", ir))
               for op in ("add", "sub", "xor", "and", "or", "shl", "lshr"))
    if ops < 60:
        return f"too few i32 ops ({ops}, need ≥60)"
    if mul < 8:
        return f"need ≥8 mul i32, got {mul}"
    if urem == 0 and mul < 20:
        return "no urem and insufficient mul for nonlinear MBA"
    return None


@register("mba_linear_only")
def mba_linear_only(ir: str) -> Optional[str]:
    # The pure linear strategy must rewrite the bitwise site without enabling
    # the advanced runtime-zero/noise-slot pipeline.
    if "mba." not in ir:
        return "no Linear MBA identity marker found"
    forbidden = ("mba.lin0", "mba.nl.", "mba.hd.", "mba.mm.",
                 "mba.idz.", "sle.", "mba.noise", "obf.mba.noise")
    leaked = [name for name in forbidden if name in ir]
    if leaked:
        return f"linear-only mode emitted advanced MBA machinery: {', '.join(leaked)}"
    return None


@register("opaque_families")
def opaque_families(ir: str) -> Optional[str]:
    if any(t in ir for t in ("obf.mba.", "obf.mod.", "obf.hash.", "obf.ptr.")):
        return None
    icmp = len(re.findall(r"\bicmp (eq|ne|ugt|ult|slt|sgt)\b", ir))
    vload = len(re.findall(r"load volatile i32", ir))
    if icmp < 20:
        return f"too few icmp ({icmp}, need ≥20)"
    if vload < 4:
        return f"too few volatile loads ({vload}, need ≥4)"
    return None


@register("mba_boolean_false")
def mba_boolean_false(ir: str) -> Optional[str]:
    # Explicit false values must disable the advanced MBA machinery rather
    # than being treated as true by the old string != "0" parser.
    if "mba." not in ir:
        return "no MBA rewrite marker found; the test did not exercise the pass"
    forbidden = ("mba.nl.", "mba.hd.", "mba.mm.", "mba.idz.",
                 "mba.noise", "obf.mba.noise", "sle.")
    leaked = [name for name in forbidden if name in ir]
    if leaked:
        return f"advanced MBA machinery unexpectedly enabled: {', '.join(leaked)}"
    return None
