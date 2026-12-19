"""IR gates for indbr, icall, and indgv.

`indbr` and `indgv` use zero-initialized address tables. `icall` supports both
its runtime-resolver mode and the legacy encrypted-table mode. Runtime resolver
cache slots are zero-initialized and populated with atomic operations.
"""

from __future__ import annotations

import re
from typing import Optional

from . import register
from ._ir import extract_fn_body


def _global_line(ir: str, marker: str) -> Optional[str]:
    for line in ir.splitlines():
        if marker in line and "global" in line and "=" in line:
            return line
    return None


def _body(ir: str, fn: str = "obf_target") -> str:
    body = extract_fn_body(ir, fn)
    return body or ""


@register("indbr_transformed", needs="ir")
def indbr_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if "indirectbr" not in body:
        return "obf_target has no indirectbr — indbr did not rewrite branches"
    line = _global_line(obf_ir, ".obf.indbr.")
    if line is None:
        return "missing .obf.indbr.* address table global"
    if "zeroinitializer" not in line:
        return f"indbr table is not a zeroinitializer (would need relocations): {line.strip()}"
    if "blockaddress" in line:
        return "indbr table initializer contains blockaddress (static relocation)"
    if "blockaddress" not in obf_ir:
        return "indbr never materialized a blockaddress in the initializer function"
    if "__obf_indbr_" not in obf_ir:
        return "missing __obf_indbr_* runtime initializer"
    return None


@register("fw_per_function_wrapped", needs="ir")
def fw_per_function_wrapped(obf_ir: str) -> Optional[str]:
    main_body = _body(obf_ir, "obf_target")
    secondary_body = _body(obf_ir, "obf_target_secondary")
    if not main_body or not secondary_body:
        return "both annotated fixture functions must be present"
    wrappers = re.findall(r"define\s+private\s+[^@\n]*@(\.fw\.[^(]+)\(", obf_ir)
    main_wrappers = [name for name in wrappers if name.startswith(".fw.obf_target.")]
    secondary_wrappers = [name for name in wrappers if name.startswith(".fw.obf_target_secondary.")]
    if len(main_wrappers) < 2:
        return f"expected multiple wrappers for obf_target, found {len(main_wrappers)}"
    if len(secondary_wrappers) < 2:
        return f"expected separate wrappers for obf_target_secondary, found {len(secondary_wrappers)}"
    if not re.search(r"call\b[^\n]*@\.fw\.obf_target\.", main_body):
        return "obf_target does not call its generated wrapper chain"
    if not re.search(r"call\b[^\n]*@\.fw\.obf_target_secondary\.", secondary_body):
        return "obf_target_secondary does not call its own generated wrapper chain"
    return None


@register("fw_external_skip", needs="ir")
def fw_external_skip(obf_ir: str) -> Optional[str]:
    main_body = _body(obf_ir, "obf_target")
    secondary_body = _body(obf_ir, "obf_target_secondary")
    if not main_body or not secondary_body:
        return "both annotated functions must be present"
    if not re.search(r"call\b[^\n]*@atoi\b", main_body):
        return "external @atoi call was wrapped despite external=skip"
    if not re.search(r"call\b[^\n]*@atoi\b", secondary_body):
        return "external @atoi call in secondary function was wrapped despite external=skip"
    for body in (main_body, secondary_body):
        for callee in ("callee_a", "callee_b"):
            if re.search(rf"call\b[^\n]*@{callee}\b", body):
                return f"internal @{callee} call was not wrapped"
    return None


@register("fw_icall_composed", needs="ir")
def fw_icall_composed(obf_ir: str) -> Optional[str]:
    main_body = _body(obf_ir, "obf_target")
    secondary_body = _body(obf_ir, "obf_target_secondary")
    if not main_body or not secondary_body:
        return "both annotated functions must be present"
    if ".fw.obf_target." not in obf_ir or ".fw.obf_target_secondary." not in obf_ir:
        return "per-function wrapper definitions are missing"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", main_body):
        return "obf_target did not route its wrapper call through icall resolver"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", secondary_body):
        return "obf_target_secondary did not get its own resolver call"
    for body in (main_body, secondary_body):
        for callee in ("callee_a", "callee_b", "atoi"):
            if re.search(rf"call\b[^\n]*@{callee}\b", body):
                return f"direct @{callee} call survived outside the wrapper chain"
    return None


@register("icall_transformed", needs="ir")
def icall_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@callee_a\b", body):
        return "direct call to @callee_a survived in obf_target"
    if re.search(r"call\b[^\n]*@callee_b\b", body):
        return "direct call to @callee_b survived in obf_target"
    if re.search(r"call\b[^\n]*@atoi\b", body):
        return "direct call to external @atoi survived in obf_target"
    # vararg must stay a direct call.
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf was rewritten or dropped; icall should have left it direct"

    has_resolver = "__obf_icall_resolver_" in obf_ir
    if has_resolver:
        if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", body):
            return "obf_target does not call its generated runtime resolver"
        if not re.search(r"switch i32", obf_ir):
            return "runtime resolver has no ID dispatch switch"
        if "@callee_a" not in obf_ir and "@atoi" not in obf_ir:
            return "runtime resolver does not reference the original callees"
        return None

    # Legacy mode remains available and keeps its relocation-free table.
    line = _global_line(obf_ir, ".obf.icall.")
    if line is None:
        return "missing icall resolver or legacy function-pointer table"
    if "zeroinitializer" not in line:
        return f"icall table is not a zeroinitializer: {line.strip()}"
    if "@callee_a" not in obf_ir and "@atoi" not in obf_ir:
        return "icall initializer does not reference the original callees"
    return None


@register("icall_external_skip", needs="ir")
def icall_external_skip(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@callee_a\b", body):
        return "internal @callee_a call was not transformed"
    if re.search(r"call\b[^\n]*@callee_b\b", body):
        return "internal @callee_b call was not transformed"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi call should remain direct with external=skip"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", body):
        return "internal calls do not use the per-function runtime resolver"
    return None


@register("icall_per_function_isolation", needs="ir")
def icall_per_function_isolation(obf_ir: str) -> Optional[str]:
    resolvers = set(re.findall(
        r"define\s+private\s+[^@\n]*@(__obf_icall_resolver_[^(]+)\(", obf_ir))
    caches = set(re.findall(
        r"@(__obf_icall_resolver_[^ \n]+\.cache)\s*=\s*private\b", obf_ir))
    if len(resolvers) < 2:
        return f"expected independent resolvers for two functions, found {len(resolvers)}"
    if len(caches) < 2:
        return f"expected independent caches for two functions, found {len(caches)}"
    if len({name.removesuffix(".cache") for name in caches}) < 2:
        return "resolver cache storage is shared instead of per-function"
    return None


@register("icall_resolver_cached", needs="ir")
def icall_resolver_cached(obf_ir: str) -> Optional[str]:
    if "__obf_icall_resolver_" not in obf_ir:
        return "generated runtime resolver is missing"
    if ".cache" not in obf_ir:
        return "runtime resolver cache global is missing"
    if not re.search(r"load atomic ptr,[^\n]*acquire", obf_ir):
        return "resolver cache does not use an atomic acquire load"
    if not re.search(r"store atomic ptr[^\n]*release", obf_ir):
        return "resolver cache does not use an atomic release store"
    body = _body(obf_ir)
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", body):
        return "obf_target does not call the runtime resolver"
    return None


@register("icall_resolver_uncached", needs="ir")
def icall_resolver_uncached(obf_ir: str) -> Optional[str]:
    if "__obf_icall_resolver_" not in obf_ir:
        return "generated runtime resolver is missing"
    if ".cache" in obf_ir:
        return "cache=0 unexpectedly emitted a resolver cache"
    if not re.search(r"switch i32", obf_ir):
        return "runtime resolver has no ID dispatch switch"
    return None

@register("indgv_transformed", needs="ir")
def indgv_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "@g_scalar" in body:
        return "direct @g_scalar reference survived in obf_target"
    if "@g_arr" in body:
        return "direct @g_arr reference survived in obf_target"
    if "@g_tls" not in body:
        return "thread-local @g_tls was rewritten; indgv must leave TLS direct"
    line = _global_line(obf_ir, ".obf.indgv.")
    if line is None:
        return "missing .obf.indgv.* global-address table"
    if "zeroinitializer" not in line:
        return f"indgv table is not a zeroinitializer: {line.strip()}"
    if "@g_scalar" not in obf_ir:
        return "indgv initializer does not take the address of @g_scalar"
    return None


@register("indirect_combo_markers", needs="ir")
def indirect_combo_markers(obf_ir: str) -> Optional[str]:
    """Combo with mba/bcf/flattening/strenc still emits all three tables
    and passes the verifier (the runner fails the opt invocation otherwise)."""
    missing = []
    if ".obf.indbr." not in obf_ir and "indirectbr" not in obf_ir:
        missing.append("indbr")
    if ".obf.icall." not in obf_ir and "__obf_icall_resolver_" not in obf_ir:
        missing.append("icall")
    if ".obf.indgv." not in obf_ir:
        missing.append("indgv")
    if missing:
        return "combo IR missing markers for: " + ", ".join(missing)
    for marker in (".obf.indbr.", ".obf.icall.", ".obf.indgv."):
        line = _global_line(obf_ir, marker)
        if line and "zeroinitializer" not in line:
            return f"{marker} table is not a zeroinitializer: {line.strip()}"
    return None
