"""IR gates for -obf-default, noobf, and -obf-exclude."""

from __future__ import annotations

from typing import Optional

from . import register
from ._ir import extract_fn_body


def _body(ir: str, fn: str) -> str:
    return extract_fn_body(ir, fn) or ""


@register("obf_default_optout", needs="ir")
def obf_default_optout(obf_ir: str) -> Optional[str]:
    """noobf on obf_target; a sibling without the attribute still gets indbr."""
    opted = _body(obf_ir, "obf_target")
    kept = _body(obf_ir, "skip_me_worker")
    if not opted or not kept:
        return "missing obf_target or skip_me_worker"
    if "indirectbr" in opted:
        return "noobf function obf_target was still rewritten by indbr"
    if "indirectbr" not in kept:
        return "skip_me_worker did not receive -obf-default (expected indirectbr)"
    return None


@register("obf_default_excluded", needs="ir")
def obf_default_excluded(obf_ir: str) -> Optional[str]:
    """-obf-exclude=skip_me leaves skip_me_worker direct; obf_target is indirect."""
    target = _body(obf_ir, "obf_target")
    skipped = _body(obf_ir, "skip_me_worker")
    opted = _body(obf_ir, "skipped_target")
    if "indirectbr" not in target:
        return "obf_target did not receive -obf-default"
    if "indirectbr" in skipped:
        return "skip_me_worker matched -obf-exclude but was still rewritten"
    if "indirectbr" in opted:
        return "skipped_target is noobf but was still rewritten"
    return None
