"""IR regression gates for the per-function FunctionWrapper pass."""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


@register("fw_per_function", needs="ir")
def fw_per_function(obf_ir: str) -> Optional[str]:
    primary = extract_fn_body(obf_ir, "obf_target") or ""
    secondary = extract_fn_body(obf_ir, "obf_target_secondary") or ""
    if not primary or not secondary:
        return "both annotated functions must remain defined"

    primary_wrappers = re.findall(
        r"^define private [^\n]*@\.fw\.obf_target\.[^ (]+\(",
        obf_ir, re.MULTILINE)
    secondary_wrappers = re.findall(
        r"^define private [^\n]*@\.fw\.obf_target_secondary\.[^ (]+\(",
        obf_ir, re.MULTILINE)

    if len(primary_wrappers) != 4:
        return f"obf_target depth=2 with two call sites should emit 4 wrappers; got {len(primary_wrappers)}"
    if len(secondary_wrappers) != 1:
        return f"secondary depth=1 with one eligible call should emit 1 wrapper; got {len(secondary_wrappers)}"

    if not re.search(r"call\b[^\n]*@\.fw\.obf_target\.", primary):
        return "obf_target does not call its own wrapper chain"
    if not re.search(r"call\b[^\n]*@\.fw\.obf_target_secondary\.", secondary):
        return "secondary function does not call its own wrapper"
    if re.search(r"call\b[^\n]*@fw_helper_[ab]\b", primary):
        return "direct helper call survived in obf_target"
    if re.search(r"call\b[^\n]*@fw_helper_b\b", secondary):
        return "direct internal helper call survived in secondary function"
    if not re.search(r"call\b[^\n]*@atoi\b", secondary):
        return "external=skip must leave @atoi direct"
    if "@fw_helper_a" not in obf_ir or "@fw_helper_b" not in obf_ir:
        return "wrapper bodies lost their original callees"
    return None


@register("fw_icall_composed", needs="ir")
def fw_icall_composed(obf_ir: str) -> Optional[str]:
    body = extract_fn_body(obf_ir, "obf_target") or ""
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@\.fw\.obf_target\.", body):
        return "icall did not indirect the outer call to the fw wrapper"
    if "icall.target" not in body and "icall.disp" not in body:
        return "composed caller is missing an icall indirect target"
    if re.search(r"call\b[^\n]*@fw_helper_[ab]\b", body):
        return "original caller still contains a direct helper call"
    if "@.fw.obf_target." not in obf_ir:
        return "generated fw wrappers are missing"
    if not re.search(r"@\.obf\.icall\.t\.[0-9A-Fa-f]+", obf_ir):
        return "composed icall table is missing"
    return None
