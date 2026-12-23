"""indbr / icall / indgv tests for the independent indirect backends."""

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

    # indbr: default excludes loop bodies; explicit include remains available.
    ann_br = ann_specs([pass_spec("indbr", {
        "prob": 100, "loops": "skip"
    })])
    reg.add(name="rt_indbr_ir", passes=["indbr"], ann_override=ann_br,
            src_override=branches(ann_br), gates=["indbr_transformed"],
            category="pass")

    ann_br_loop = ann_specs([pass_spec("indbr", {
        "prob": 100, "loops": "include"
    })])
    reg.add(name="rt_indbr_loop_include", passes=["indbr"],
            ann_override=ann_br_loop, src_override=branches(ann_br_loop),
            gates=["indbr_transformed"], category="pass")

    ann_br_module = ann_specs([pass_spec("indbr", {
        "prob": 100, "scope": "module"
    })])
    reg.add(name="rt_indbr_module_scope_rejected", passes=["indbr"],
            ann_override=ann_br_module, src_override=branches(ann_br_module),
            gates=["indbr_scope_rejected"], category="pass")

    reg.add(name="rt_indbr_seed", passes=["indbr"], ann_override=ann_br,
            src_override=branches(ann_br), gates=["seed_determinism"],
            category="pass")

    # icall: shared shuffled table by default. Imports and varargs stay direct.
    # Default level is 2, so the table is runtime-masked.
    ann_call = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip"
    })])
    reg.add(name="rt_icall_scalar_cells", passes=["icall"],
            ann_override=ann_call, src_override=calls(ann_call),
            gates=["icall_transformed", "icall_runtime_mask",
                   "icall_no_plaintext_cells"], category="pass")

    ann_call_l1 = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip", "level": 1
    })])
    reg.add(name="rt_icall_level1", passes=["icall"],
            ann_override=ann_call_l1, src_override=calls(ann_call_l1),
            gates=["icall_transformed", "icall_no_plaintext_cells"],
            category="pass")

    ann_call_l2 = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip", "level": 2
    })])
    reg.add(name="rt_icall_level2", passes=["icall"],
            ann_override=ann_call_l2, src_override=calls(ann_call_l2),
            gates=["icall_transformed", "icall_runtime_mask",
                   "icall_no_plaintext_cells"], category="pass")

    ann_call_l3 = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip", "level": 3
    })])
    reg.add(name="rt_icall_level3", passes=["icall"],
            ann_override=ann_call_l3, src_override=calls(ann_call_l3),
            gates=["icall_level3_dispatch", "icall_no_plaintext_cells"],
            category="pass")

    ann_call_multi = ann_specs([pass_spec("icall", {
        "prob": 100, "maxSites": 16, "scope": "function"
    })])
    ann_call_secondary = ann_specs([pass_spec("icall", {
        "prob": 100, "maxSites": 16, "scope": "function"
    })])
    reg.add(name="rt_icall_per_function_isolation", passes=["icall"],
            ann_override=ann_call_multi,
            src_override=programs.render(
                "indirect.calls_multi", annotation=ann_call_multi,
                annotation_secondary=ann_call_secondary),
            gates=["icall_per_function_isolation"], category="pass")

    reg.add(name="rt_icall_seed", passes=["icall"], ann_override=ann_call,
            src_override=calls(ann_call), gates=["seed_determinism"],
            category="pass")

    ann_call_loop = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip"
    })])
    reg.add(name="rt_icall_loop_skip", passes=["icall"],
            ann_override=ann_call_loop,
            src_override=programs.render(
                "indirect.calls_loop", annotation=ann_call_loop),
            gates=["icall_loop_skip"], category="pass")

    ann_call_loop_include = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "include"
    })])
    reg.add(name="rt_icall_loop_include", passes=["icall"],
            ann_override=ann_call_loop_include,
            src_override=programs.render(
                "indirect.calls_loop", annotation=ann_call_loop_include),
            gates=["icall_loop_include"], category="pass")

    ann_call_external = ann_specs([pass_spec("icall", {
        "prob": 100, "external": "skip"
    })])
    reg.add(name="rt_icall_external_skip", passes=["icall"],
            ann_override=ann_call_external,
            src_override=calls(ann_call_external),
            gates=["icall_transformed"], category="pass")

    ann_call_external_include = ann_specs([pass_spec("icall", {
        "prob": 100, "external": "include"
    })])
    reg.add(name="rt_icall_external_include", passes=["icall"],
            ann_override=ann_call_external_include,
            src_override=programs.render(
                "indirect.calls_external",
                annotation=ann_call_external_include),
            gates=["icall_external_include"], category="pass")

    # local=true permits default-visible targets only when LLVM marks them
    # dso_local, so the linker guarantees local binding.
    ann_call_local = ann_specs([pass_spec("icall", {
        "prob": 100, "local": "true"
    })])
    reg.add(name="rt_icall_dso_local", passes=["icall"],
            ann_override=ann_call_local,
            src_override=calls(ann_call_local),
            gates=["icall_transformed"], category="pass")

    # C++ fixture exercises invoke/unwind and ABI attributes on indirect calls.
    ann_call_abi = ann_specs([pass_spec("icall", {
        "prob": 100, "loops": "skip"
    })])
    reg.add(name="rt_icall_cpp_abi_eh", passes=["icall"],
            ann_override=ann_call_abi,
            src_override=programs.render(
                "indirect.calls_abi", annotation=ann_call_abi),
            gates=["icall_abi_invoke"], category="cpp",
            expect_no_skips=False)

    # indgv: shuffled pointer table with decoys and per-site decoding.
    ann_gv = ann_specs([pass_spec("indgv", {
        "prob": 100, "maxSites": 32
    })])
    reg.add(name="rt_indgv_ir", passes=["indgv"], ann_override=ann_gv,
            src_override=globs(ann_gv), gates=["indgv_transformed"],
            category="pass")

    reg.add(name="rt_indgv_nested_constexpr", passes=["indgv"],
            ann_override=ann_gv,
            src_override=programs.render(
                "indirect.globals_constexpr", annotation=ann_gv),
            gates=["indgv_nested_constexpr"], category="pass")

    reg.add(name="rt_indgv_conditional_pointer", passes=["indgv"],
            ann_override=ann_gv,
            src_override=programs.render(
                "indirect.globals_phi", annotation=ann_gv),
            gates=["indgv_phi_incoming"], category="pass")

    reg.add(name="rt_indgv_atomic_volatile", passes=["indgv"],
            ann_override=ann_gv,
            src_override=programs.render(
                "indirect.globals_atomic_volatile", annotation=ann_gv),
            gates=["indgv_atomic_volatile"], category="pass")

    ann_gv_mod = ann_specs([pass_spec("indgv", {
        "prob": 100, "maxSites": 32, "scope": "module"
    })])
    reg.add(name="rt_indgv_module_scope", passes=["indgv"],
            ann_override=ann_gv_mod, src_override=globs(ann_gv_mod),
            gates=["indgv_transformed"], category="pass")

    ann_gv_l1 = ann_specs([pass_spec("indgv", {
        "prob": 100, "maxSites": 32, "level": 1
    })])
    reg.add(name="rt_indgv_level1", passes=["indgv"],
            ann_override=ann_gv_l1, src_override=globs(ann_gv_l1),
            gates=["indgv_transformed"], category="pass")

    ann_gv_l3 = ann_specs([pass_spec("indgv", {
        "prob": 100, "level": 3
    })])
    reg.add(name="rt_indgv_level3_seed", passes=["indgv"],
            ann_override=ann_gv_l3, src_override=globs(ann_gv_l3),
            gates=["seed_determinism"], category="pass")

    ann_br_l3 = ann_specs([pass_spec("indbr", {
        "prob": 100, "loops": "skip", "level": 3
    })])
    reg.add(name="rt_indbr_level3", passes=["indbr"],
            ann_override=ann_br_l3, src_override=branches(ann_br_l3),
            gates=["indbr_transformed"], category="pass")

    ann_br_pic = ann_specs([pass_spec("indbr", {
        "prob": 100, "loops": "skip", "level": 3, "scope": "function"
    })])
    reg.add(name="rt_indbr_pic_relative", passes=["indbr"],
            ann_override=ann_br_pic, src_override=branches(ann_br_pic),
            gates=["indbr_transformed"], category="pass")

    ann_combo = ann_specs([
        pass_spec("mba", {"prob": 100, "depth": 2, "maxSites": 80}),
        pass_spec("bcf", {"prob": 50, "loop": 1}),
        pass_spec("flattening", {"minBlocks": 2, "maxBlocks": 4000}),
        pass_spec("strenc", {"minlen": 4}),
        pass_spec("indbr", {"prob": 100, "loops": "skip"}),
        pass_spec("icall", {"prob": 100, "loops": "skip"}),
        pass_spec("indgv", {"prob": 100}),
    ])
    reg.add(name="rt_indirect_combo",
            passes=["mba", "bcf", "flattening", "strenc",
                    "indbr", "icall", "indgv"],
            ann_override=ann_combo,
            src_override=combo(ann_combo, "INDIRECT_COMBO_SECRET"),
            extra_opts=_BUDGET,
            gates=["indirect_combo_markers"], category="pass")
