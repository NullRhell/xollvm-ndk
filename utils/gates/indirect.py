"""IR gates for indbr, icall, and indgv.

The passes are PIC-safe only when the address table is a zeroinitializer
(no static pointer relocations). blockaddress / function / global addresses
are materialized in the runtime initializer, not in the table's initializer.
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


@register("icall_transformed", needs="ir")
def icall_transformed(obf_ir: str) -> Optional[str]:
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@callee_a\b", body):
        return "direct call to @callee_a survived in obf_target"
    if re.search(r"call\b[^\n]*@callee_b\b", body):
        return "direct call to @callee_b survived in obf_target"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi should remain direct by default"
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf was rewritten or dropped"
    if "__obf_icall_resolver_" in obf_ir:
        if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", body):
            return "obf_target does not call its runtime resolver"
        if not re.search(r"switch i32", obf_ir):
            return "runtime resolver has no ID dispatch switch"
        if "@callee_a" not in obf_ir or "@callee_b" not in obf_ir:
            return "runtime resolver does not retain both internal targets"
        if ".cache" not in obf_ir:
            return "default resolver cache global is missing"
        if not re.search(r"load atomic ptr,[^\n]*acquire", obf_ir):
            return "resolver cache has no acquire load"
        if not re.search(r"store atomic ptr[^\n]*release", obf_ir):
            return "resolver cache has no release store"
        return None
    line = _global_line(obf_ir, ".obf.icall.")
    if line is None:
        return "missing runtime resolver or legacy pointer table"
    if "zeroinitializer" not in line:
        return f"icall table is not a zeroinitializer: {line.strip()}"
    if "@callee_a" not in obf_ir or "@callee_b" not in obf_ir:
        return "legacy table does not reference both internal callees"
    if ".guard" not in obf_ir or "cmpxchg" not in obf_ir:
        return "legacy table has no atomic initialization guard"
    if "load atomic" not in obf_ir or "store atomic" not in obf_ir:
        return "legacy table has no acquire/release initialization"
    return None


@register("icall_dual_share_transformed", needs="ir")
def icall_dual_share_transformed(obf_ir: str) -> Optional[str]:
    """Both XOR shares must be emitted separately and decoded at the call site."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    for callee in ("callee_a", "callee_b"):
        if re.search(rf"call\b[^\n]*@{callee}\b", body):
            return f"direct @{callee} call survived in dual-share mode"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi should remain direct by default"
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf should remain direct"
    share_lines = [
        line for line in obf_ir.splitlines()
        if ".obf.icall.dual.obf_target." in line and "global" in line
    ]
    if len(share_lines) != 2:
        return f"expected two private share globals, found {len(share_lines)}"
    if any("zeroinitializer" not in line for line in share_lines):
        return "dual-share globals must use zeroinitializer (no static pointer relocations)"
    if len(re.findall(r"load volatile i64", body)) < 2:
        return "call site must load both shares volatile"
    if "xor i64" not in body or "inttoptr i64" not in body:
        return "call site does not reconstruct the pointer from both shares"
    if "ptrtoint ptr @callee_a" not in obf_ir or "ptrtoint ptr @callee_b" not in obf_ir:
        return "runtime initializer must materialize both target addresses"
    if len(re.findall(r"store volatile i64", obf_ir)) < 4:
        return "runtime initializer must publish both shares for each target"
    if ".guard" not in obf_ir or "cmpxchg" not in obf_ir:
        return "dual-share initializer is missing its atomic initialization guard"
    if "load atomic i8" not in obf_ir or "store atomic i8" not in obf_ir:
        return "dual-share initializer is missing acquire/release publication"
    if "__obf_icall_resolver_" in obf_ir:
        return "dual-share mode unexpectedly emitted the resolver backend"
    return None


@register("icall_polymorphic_transformed", needs="ir")
def icall_polymorphic_transformed(obf_ir: str) -> Optional[str]:
    """Polymorphic mode must use its own permuted branch-chain resolver."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "__obf_icall_poly_obf_target" not in obf_ir:
        return "polymorphic resolver function is missing"
    if not re.search(r"call\b[^\n]*@__obf_icall_poly_obf_target", body):
        return "obf_target does not call the polymorphic resolver"
    poly = re.search(
        r"define private [^\n]*@__obf_icall_poly_obf_target\([^\n]*?\n} ",
        obf_ir, re.DOTALL)
    if not poly:
        poly = re.search(
            r"define private [^\n]*@__obf_icall_poly_obf_target\([^\n]*?\n}",
            obf_ir, re.DOTALL)
    if not poly:
        return "could not isolate polymorphic resolver body"
    resolver = poly.group(0)
    if "switch i32" in resolver:
        return "polymorphic resolver unexpectedly uses switch dispatch"
    if not any(op in resolver for op in ("icmp eq i32", "icmp uge i32")):
        return "polymorphic resolver has no equality or range-based dispatch"
    if "br i1" not in resolver:
        return "polymorphic resolver has no conditional branch dispatch"
    if "poly.test." not in resolver and "poly.tree." not in resolver:
        return "polymorphic resolver has no recognized dispatch topology"
    if "@callee_a" not in resolver or "@callee_b" not in resolver:
        return "polymorphic resolver does not retain both internal targets"
    if "__obf_icall_resolver_" in resolver:
        return "polymorphic resolver unexpectedly uses the standard resolver"
    if re.search(r"call\b[^\n]*@callee_[ab]\b", body):
        return "direct internal call survived polymorphic mode"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi should remain direct"
    return None


@register("icall_percallsite_transformed", needs="ir")
def icall_percallsite_transformed(obf_ir: str) -> Optional[str]:
    """Every callsite must own a distinct single-target table and initializer."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if re.search(r"call\b[^\n]*@callee_[ab]\b", body):
        return "direct internal call survived percallsite mode"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi should remain direct"
    tables = [
        line for line in obf_ir.splitlines()
        if ".obf.icall.percallsite.obf_target." in line
        and ".tab =" in line and "global" in line
    ]
    if len(tables) != 2:
        return f"expected two independent one-slot tables, found {len(tables)}"
    if any("[1 x i64] zeroinitializer" not in line for line in tables):
        return "each per-callsite table must be a one-slot zeroinitializer"
    inits = re.findall(
        r"define private void @__obf_icall\.percallsite\.obf_target\.",
        obf_ir)
    if len(inits) != 2:
        return f"expected two independent initializers, found {len(inits)}"
    if len(re.findall(r"load volatile i64", body)) != 2:
        return "expected one volatile encoded-slot load per callsite"
    if "inttoptr i64" not in body:
        return "per-callsite decoding does not reconstruct function pointers"
    if ".obf.icall.percallsite.obf_target." not in obf_ir:
        return "per-callsite globals are missing"
    return None


@register("icall_resolver_cached", needs="ir")
def icall_resolver_cached(obf_ir: str) -> Optional[str]:
    if "__obf_icall_resolver_" not in obf_ir:
        return "runtime resolver is missing"
    if ".cache" not in obf_ir:
        return "resolver cache global is missing"
    if not re.search(r"load atomic ptr,[^\n]*acquire", obf_ir):
        return "resolver cache has no acquire load"
    if not re.search(r"store atomic ptr[^\n]*release", obf_ir):
        return "resolver cache has no release store"
    return None


@register("icall_resolver_uncached", needs="ir")
def icall_resolver_uncached(obf_ir: str) -> Optional[str]:
    if "__obf_icall_resolver_" not in obf_ir:
        return "runtime resolver is missing"
    if ".cache" in obf_ir:
        return "cache=0 unexpectedly emitted a cache global"
    if not re.search(r"switch i32", obf_ir):
        return "runtime resolver has no ID dispatch switch"
    return None


@register("icall_per_function_isolation", needs="ir")
def icall_per_function_isolation(obf_ir: str) -> Optional[str]:
    primary = _body(obf_ir, "obf_target")
    secondary = _body(obf_ir, "obf_target_secondary")
    if not primary or not secondary:
        return "both annotated callers must remain defined"
    resolvers = re.findall(r"^define private [^\n]*@(__obf_icall_resolver_[^(]+)\(", obf_ir, re.MULTILINE)
    if len(resolvers) < 2:
        return f"expected two private resolvers, found {len(resolvers)}"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_obf_target\b", primary):
        return "primary function does not call its own resolver"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_obf_target_secondary\b", secondary):
        return "secondary function does not call its own resolver"
    if "__obf_icall_resolver_obf_target.cache" not in obf_ir:
        return "primary function cache is missing"
    if "__obf_icall_resolver_obf_target_secondary.cache" in obf_ir:
        return "secondary cache should be absent for cache=0"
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



@register("indgv_atomic_volatile", needs="ir")
def indgv_atomic_volatile(obf_ir: str) -> Optional[str]:
    """Atomic and volatile accesses must keep their memory semantics."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    if "@g_volatile" in body:
        return "direct @g_volatile reference survived in obf_target"
    if "@g_atomic" in body:
        return "direct @g_atomic reference survived in obf_target"
    if "@g_tls" not in body:
        return "thread-local @g_tls was rewritten; TLS must remain direct"
    if "atomicrmw" not in body:
        return "atomic read-modify-write operation is missing"
    if "volatile" not in body:
        return "volatile memory access marker is missing"
    if ".obf.indgv." not in obf_ir:
        return "missing encrypted indgv address table"
    if ".guard" not in obf_ir or "cmpxchg" not in obf_ir:
        return "indgv table is missing its atomic initialization guard"
    return None

@register("indirect_combo_markers", needs="ir")
def indirect_combo_markers(obf_ir: str) -> Optional[str]:
    """Combo with mba/bcf/flattening/strenc emits indirect markers and verifies."""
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


@register("icall_external_skip", needs="ir")
def icall_external_skip(obf_ir: str) -> Optional[str]:
    """Internal calls use the resolver; external and vararg calls stay direct."""
    body = _body(obf_ir)
    if not body:
        return "obf_target body missing"
    for callee in ("callee_a", "callee_b"):
        if re.search(rf"call\b[^\n]*@{callee}\b", body):
            return f"internal @{callee} call was not transformed"
    if not re.search(r"call\b[^\n]*@atoi\b", body):
        return "external @atoi call should remain direct with external=skip"
    if not re.search(r"call\b[^\n]*@printf\b", body):
        return "vararg @printf should remain direct"
    if not re.search(r"call\b[^\n]*@__obf_icall_resolver_", body):
        return "internal calls do not use the per-function runtime resolver"
    return None
