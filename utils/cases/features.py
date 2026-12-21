"""Feature gates: MBA-advanced and opaque-predicate families."""

from __future__ import annotations

import programs

from ._common import Registry, ann_extra


def register(reg: Registry, **_opts) -> None:
    _FOUTLINE = "obf: foutline(prob=100,maxSites=1,minInsts=5,maxInsts=40)"
    reg.add(
        name="rt_foutline_scalar_block", passes=["foutline"],
        ann_override=_FOUTLINE,
        src_override=programs.render(
            "foutline.basic", annotation=_FOUTLINE),
        gates=["foutline"], category="feature",
    )

    _LINEAR_MBA = "obf: mba(strategy=linear,prob=100,maxSites=32)"
    for op in ("and", "or", "xor"):
        reg.add(
            name=f"rt_mba_linear_{op}", passes=["mba"],
            ann_override=_LINEAR_MBA,
            src_override=programs.render(
                f"mba_ops.{op}32", annotation=_LINEAR_MBA),
            gates=["mba_linear_only"], category="feature",
        )
    reg.add(
        name="rt_mba_advanced", passes=["mba"],
        ann_override=ann_extra("mba_advanced"),
        gates=["mba_advanced"], category="feature",
    )
    _MBA_FALSE = (
        "obf: mba(prob=100,depth=2,maxSites=64,"
        "enableNonLinear=false,enableLayered=off,"
        "inputZero=no,inputZeroReplace=false,sle=0,sleReplace=off)"
    )
    reg.add(
        name="rt_mba_boolean_false_flags", passes=["mba"],
        ann_override=_MBA_FALSE,
        src_override=programs.render(
            "mba_ops.and32", annotation=_MBA_FALSE),
        gates=["mba_boolean_false"], category="feature",
    )
    # Correctness regression for the applyMBARecursive operand-freeze fix
    # (MBAUtils.cpp): feeds a poison-tainted i32 (oversized shl/lshr, per
    # LLVM's LangRef "Poison Values") into add/sub/and/or/xor binops that
    # MBA is free to rewrite/duplicate, at the strongest MBA preset. See
    # programs/mba_ops/poison_operand.c.tmpl for why the poison-derived
    # terms are kept out of the observable return value.
    reg.add(
        name="rt_mba_poison_operand", passes=["mba"],
        ann_override=ann_extra("mba_advanced"),
        src_override=programs.render(
            "mba_ops.poison_operand", annotation=ann_extra("mba_advanced")),
        gates=["mba_advanced"], category="feature",
    )
    reg.add(
        name="rt_opaque_families", passes=["flattening", "bcf"],
        ann_override=ann_extra("opaque_families"),
        gates=["opaque_families"], category="feature",
    )
