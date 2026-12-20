"""indbr / icall / indgv correctness, IR-shape, and combo tests."""

from __future__ import annotations

import programs

from ._common import Registry, ann_specs, pass_spec


_BUDGET = ["--obf-ir-budget-multiplier=500"]


def register(reg: Registry, **_opts) -> None:
    branches = lambda ann: programs.render("indirect.branches", annotation=ann)
    calls = lambda ann: programs.render("indirect.calls", annotation=ann)
    globs = lambda ann: programs.render("indirect.globals", annotation=ann)
    combo = lambda ann, secret: programs.render(
        "indirect.combo", annotation=ann, secret=secret)

    ann_br = ann_specs([pass_spec("indbr", {"prob": 100})])
    reg.add(name="rt_indbr_ir", passes=["indbr"], ann_override=ann_br,
            src_override=branches(ann_br), gates=["indbr_transformed"],
            category="pass")
    reg.add(name="rt_indbr_module_scope", passes=["indbr"],
            ann_override=ann_specs([pass_spec("indbr", {"prob": 100, "scope": "module"})]),
            src_override=branches(ann_specs([pass_spec("indbr", {"prob": 100, "scope": "module"})])),
            gates=["indbr_transformed"], category="pass")
    reg.add(name="rt_indbr_level1", passes=["indbr"],
            ann_override=ann_specs([pass_spec("indbr", {"level": 1})]),
            src_override=branches(ann_specs([pass_spec("indbr", {"level": 1})])),
            category="pass")
    reg.add(name="rt_indbr_seed", passes=["indbr"], ann_override=ann_br,
            src_override=branches(ann_br), gates=["seed_determinism"],
            category="pass")

    # Public callhiding alias must resolve to the same encrypted indirect-call pass.
    ann_call = ann_specs([pass_spec("callhiding", {"prob": 100})])
    reg.add(name="rt_callhiding_alias", passes=["icall"], ann_override=ann_call,
            src_override=calls(ann_call),
            gates=["icall_transformed", "icall_resolver_cached"],
            category="pass")

    ann_call_nocache = ann_specs([pass_spec("icall", {"prob": 100, "cache": 0})])
    reg.add(name="rt_icall_resolver_no_cache", passes=["icall"],
            ann_override=ann_call_nocache,
            src_override=calls(ann_call_nocache),
            gates=["icall_resolver_uncached"], category="pass")

    ann_call_primary = ann_specs([pass_spec("icall", {"prob": 100, "cache": 1})])
    ann_call_secondary = ann_specs([pass_spec("icall", {"prob": 100, "cache": 0})])
    reg.add(name="rt_icall_per_function_isolation", passes=["icall"],
            ann_override=ann_call_primary,
            src_override=programs.render("indirect.calls_multi",
                                         annotation=ann_call_primary,
                                         annotation_secondary=ann_call_secondary),
            gates=["icall_per_function_isolation"], category="pass")
    ann_call_module = ann_specs([pass_spec("icall", {"prob": 100, "mode": "table", "scope": "module"})])
    reg.add(name="rt_icall_module_scope", passes=["icall"],
            ann_override=ann_call_module, src_override=calls(ann_call_module),
            gates=["icall_transformed"], category="pass")
    reg.add(name="rt_icall_eh", passes=["icall"],
            ann_override=ann_call, category="cpp", expect_no_skips=False)


    # Explicit policy coverage: external declarations remain direct.
    ann_fw_external_skip = ann_specs([pass_spec("fw", {
        "prob": 100, "depth": 2, "external": "skip"
    })])
    reg.add(name="rt_fw_external_skip", passes=["fw"],
            ann_override=ann_fw_external_skip,
            src_override=calls(ann_fw_external_skip),
            gates=["fw_external_skip"], category="pass")

    ann_call_external_skip = ann_specs([pass_spec("icall", {
        "prob": 100, "external": "skip"
    })])
    reg.add(name="rt_icall_external_skip", passes=["icall"],
            ann_override=ann_call_external_skip,
            src_override=calls(ann_call_external_skip),
            gates=["icall_external_skip"], category="pass")

    # Dual-share keeps each relative target offset across two independent
    # volatile tables. A dedicated gate checks both shares and reconstruction.
    ann_call_dual = ann_specs([pass_spec("icall", {
        "prob": 100, "mode": "dual", "scope": "function"
    })])
    reg.add(name="rt_icall_dual_share", passes=["icall"],
            ann_override=ann_call_dual,
            src_override=calls(ann_call_dual),
            gates=["icall_dual_share_transformed"], category="pass")

    # Polymorphic resolver uses a per-function permuted comparison chain,
    # deliberately separate from resolver's switch-based dispatch.
    ann_call_poly = ann_specs([pass_spec("icall", {
        "prob": 100, "mode": "polymorphic", "scope": "function"
    })])
    reg.add(name="rt_icall_polymorphic", passes=["icall"],
            ann_override=ann_call_poly,
            src_override=calls(ann_call_poly),
            gates=["icall_polymorphic_transformed"], category="pass")

    # Per-callsite mode allocates an independent one-target encrypted table,
    # key and initializer for every transformed direct call.
    ann_call_per_site = ann_specs([pass_spec("icall", {
        "prob": 100, "mode": "percallsite", "scope": "function"
    })])
    reg.add(name="rt_icall_percallsite", passes=["icall"],
            ann_override=ann_call_per_site,
            src_override=calls(ann_call_per_site),
            gates=["icall_percallsite_transformed"], category="pass")

    # Keep explicit coverage for the legacy encrypted-pointer-table backend.
    ann_call_table = ann_specs([pass_spec("icall", {
        "prob": 100, "mode": "table"
    })])
    reg.add(name="rt_icall_table_legacy", passes=["icall"],
            ann_override=ann_call_table,
            src_override=calls(ann_call_table),
            gates=["icall_transformed"], category="pass")

    ann_gv = ann_specs([pass_spec("indgv", {"prob": 100})])
    reg.add(name="rt_indgv_ir", passes=["indgv"], ann_override=ann_gv,
            src_override=globs(ann_gv), gates=["indgv_transformed"],
            category="pass")

    ann_gv_atomic = ann_specs([pass_spec("indgv", {"prob": 100})])
    reg.add(name="rt_indgv_atomic_volatile", passes=["indgv"],
            ann_override=ann_gv_atomic,
            src_override=programs.render(
                "indirect.globals_atomic_volatile", annotation=ann_gv_atomic),
            gates=["indgv_atomic_volatile"], category="pass")

    # CFG passes first, then the indirect passes, plus strenc. vm is omitted:
    # it conflicts with both flattening and indbr.
    ann_combo = ann_specs([
        pass_spec("mba", {"prob": 100, "depth": 2, "maxSites": 80}),
        pass_spec("bcf", {"prob": 50, "loop": 1}),
        pass_spec("flattening", {"minBlocks": 2, "maxBlocks": 4000}),
        pass_spec("strenc", {"minlen": 4}),
        pass_spec("indbr", {"prob": 100}),
        pass_spec("icall", {"prob": 100}),
        pass_spec("indgv", {"prob": 100}),
    ])
    reg.add(name="rt_indirect_combo",
            passes=["mba", "bcf", "flattening", "strenc", "indbr", "icall", "indgv"],
            ann_override=ann_combo,
            src_override=combo(ann_combo, "INDIRECT_COMBO_SECRET"),
            extra_opts=_BUDGET,
            gates=["indirect_combo_markers"],
            category="pass")
