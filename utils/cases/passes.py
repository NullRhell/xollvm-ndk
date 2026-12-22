"""Individual-pass correctness, combo, kitchen-sink, and complex-logic tests."""

from __future__ import annotations

import programs

from ._common import (
    ALL_PASSES_WITH_ADEC, PASSES, Registry, TestCase, ann_extra, ann_specs,
    pass_spec,
)


# `vm` conflicts with `flattening` and with `indbr` (enforceConflicts fatal).
# Keep the experimental local passes out of broad strict combos: shuffle,
# structaccess, aliasaccess, and bbdup have dedicated fixtures so a missing
# eligible site in an unrelated function does not become a false strict-skip failure.
# vm tests live in cases/vm.py; indirect IR checks live in cases/indirect.py.
_COMBO_PASSES         = [p for p in PASSES if p not in ("vm", "shuffle", "structaccess", "aliasaccess", "bbdup")]
_COMBO_PASSES_W_ADEC  = [p for p in ALL_PASSES_WITH_ADEC if p not in ("vm", "shuffle", "structaccess", "aliasaccess")]


def register(reg: Registry, **_opts) -> None:
    # ── Individual Pass Correctness ───────────────────────────────────
    for p in PASSES:
        reg.add(name=f"rt_{p}", passes=[p], category="pass")

    # ── vcall: encrypted, runtime-initialized vtable (encryptTable) ────
    # Non-merged path only. Off (default) must stay byte-identical to the
    # plaintext vtable -- covered by rt_vcall above and rt_vcall_enctable_off
    # below as an explicit control. On must still be correct: the ctor fills
    # ptrtoint(entry) XOR K into a mutable table at runtime, decrypted again
    # at the callsite.
    reg.add(name="rt_vcall_enctable", passes=["vcall"],
            ann_override=ann_specs([pass_spec("vcall", {"prob": 100, "encTable": 1})]),
            category="pass")
    reg.add(name="rt_vcall_enctable_off", passes=["vcall"],
            ann_override=ann_specs([pass_spec("vcall", {"prob": 100, "encTable": 0})]),
            category="pass")
    reg.add(name="rt_vcall_enctable_seed_determinism", passes=["vcall"],
            ann_override=ann_specs([pass_spec("vcall", {"prob": 100, "encTable": 1})]),
            gates=["seed_determinism"], category="pass")

    # Two independently annotated callers share the same encrypted callee
    # tables. This catches caller-derived key mismatches in encryptTable mode.
    _vcall_shared_ann = ann_specs([
        pass_spec("vcall", {"prob": 100, "encTable": 1})
    ])
    reg.add(
        name="rt_vcall_enctable_multi_caller",
        passes=["vcall"],
        ann_override=_vcall_shared_ann,
        src_override=programs.render(
            "indirect.calls_multi",
            annotation=_vcall_shared_ann,
            annotation_secondary=_vcall_shared_ann,
        ),
        gates=["vcall_shared_enctable"],
        category="pass",
    )
    # Non-merged mode must honor opaqueNames and decoys too. The two
    # callers share each callee's profile-specific table.
    _vcall_opaque_decoys = ann_specs([
        pass_spec("vcall", {
            "prob": 100, "opaqueNames": 1, "decoys": 1,
            "decoyMin": 2, "decoyMax": 3, "encTable": 0,
        })
    ])
    reg.add(
        name="rt_vcall_nonmerged_opaque_decoys",
        passes=["vcall"],
        ann_override=_vcall_opaque_decoys,
        src_override=programs.render(
            "indirect.calls_multi",
            annotation=_vcall_opaque_decoys,
            annotation_secondary=_vcall_opaque_decoys,
        ),
        gates=["vcall_nonmerged_flags"],
        category="pass",
    )
    _vcall_enc_opaque_decoys = ann_specs([
        pass_spec("vcall", {
            "prob": 100, "encTable": 1, "opaqueNames": 1,
            "decoys": 1, "decoyMin": 2, "decoyMax": 3,
        })
    ])
    reg.add(
        name="rt_vcall_encrypted_opaque_decoys",
        passes=["vcall"],
        ann_override=_vcall_enc_opaque_decoys,
        src_override=programs.render(
            "indirect.calls_multi",
            annotation=_vcall_enc_opaque_decoys,
            annotation_secondary=_vcall_enc_opaque_decoys,
        ),
        gates=["vcall_encrypted_opaque_decoys"],
        category="pass",
    )
    # Mixed-case keys and explicit false strings must be parsed correctly.
    _vcall_merge_flags = ann_specs([
        pass_spec("vcall", {
            "prob": 100, "mergeVTABLES": "true",
            "opaqueNames": "false", "decoys": "false",
            "encTable": "false",
        })
    ])
    reg.add(
        name="rt_vcall_merge_flag_case_and_false",
        passes=["vcall"],
        ann_override=_vcall_merge_flags,
        src_override=programs.render(
            "indirect.calls_multi",
            annotation=_vcall_merge_flags,
            annotation_secondary=_vcall_merge_flags,
        ),
        gates=["vcall_merge_flags"],
        category="pass",
    )

    # StructAccess uses a real aggregate with direct constant field GEPs.
    _structaccess_ann = ann_specs([
        pass_spec("structaccess", {"prob": 100, "maxSites": 64})
    ])
    reg.add(
        name="rt_structaccess_struct_value",
        passes=["structaccess"],
        ann_override=_structaccess_ann,
        src_override=programs.render(
            "structaccess.fields", annotation=_structaccess_ann),
        gates=["structaccess"],
        category="pass",
    )

    # AliasAccess routes a non-escaping scalar alloca through a local
    # pointer slot. The fixture is compiled at -O0 by the shared runner.
    _aliasaccess_ann = ann_specs([
        pass_spec("aliasaccess", {"prob": 100, "maxSites": 16})
    ])
    reg.add(
        name="rt_aliasaccess_local_scalar",
        passes=["aliasaccess"],
        ann_override=_aliasaccess_ann,
        src_override=programs.render(
            "aliasaccess.local_scalar", annotation=_aliasaccess_ann),
        gates=["aliasaccess"],
        category="pass",
    )

    # Basic block duplication fixture creates a join block with two
    # predecessors and a simple integer-load/compare branch.
    _bbdup_ann = ann_specs([
        pass_spec("bbdup", {"prob":  100, "maxSites": 4})
    ])
    reg.add(
        name="rt_bbdup_diamond",
        passes=["bbdup"],
        ann_override=_bbdup_ann,
        src_override=programs.render(
            "bbdup.diamond", annotation=_bbdup_ann),
        gates=["bbdup"],
        category="pass",
    )

    # ── Combos ────────────────────────────────────────────────────────
    # Combo pipelines stack MBA + Substitution + flattening + bcf etc.,
    # each of which can multiply IR independently. The default 50x IR
    # budget is calibrated for a single pass; under strict-skip
    # enforcement the kitchen-sink pipeline needs a much larger headroom
    # so flattening (post-bcf) does not bail out via the budget gate.
    _COMBO_BUDGET = ["--obf-ir-budget-multiplier=500"]

    reg.add(name="rt_combo_all", passes=_COMBO_PASSES,
            extra_opts=_COMBO_BUDGET, category="pass")
    reg.add(
        name="rt_kitchen_sink",
        passes=_COMBO_PASSES_W_ADEC,
        ann_override=ann_extra("kitchen_sink"),
        extra_opts=_COMBO_BUDGET,
        expect_enabled=["mba", "substitution", "vcall", "split", "bcf",
                        "sdiff", "flattening", "shield", "strenc", "adec"],
        category="pass",
    )

    # ── Big Functions / Complex Logic ─────────────────────────────────
    reg.add(name="rt_complex_logic_flat",
            passes=["flattening"], category="pass")
    reg.add(name="rt_complex_logic_heavy",
            passes=["flattening", "bcf", "mba", "split"],
            extra_opts=_COMBO_BUDGET, category="pass")
