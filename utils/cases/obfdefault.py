"""-obf-default: whole-TU spec, merge, noobf, -obf-exclude, strenc+indirect."""

from __future__ import annotations

import programs

from ._common import Registry


_MBA = "mba(prob=100,depth=2,maxSites=80)"
_UNIT_SECRET = "DEFAULT_SECRET"


def _unit(ann: str) -> str:
    return programs.render("default.unit", annotation=ann, secret=_UNIT_SECRET)


def register(reg: Registry, **_opts) -> None:
    # No explicit passes. -obf-default alone must enable mba. "obf: " is an
    # empty annotation so the merge has nothing to add.
    reg.add(name="obf_default_global", passes=[],
            ann_override="obf: ",
            extra_opts=[f"-obf-default={_MBA}"],
            expect_enabled=["mba"],
            expect_order=["mba"],
            category="pass")

    # The "obf: " prefix form is accepted, not only a bare spec.
    reg.add(name="obf_default_prefixed", passes=[],
            ann_override="obf: ",
            extra_opts=['-obf-default=obf: mba(prob=100,depth=2,maxSites=80)'],
            expect_enabled=["mba"],
            expect_order=["mba"],
            category="pass")

    # Explicit bcf is appended; explicit mba(prob=100) overrides the default prob.
    reg.add(name="obf_default_merge", passes=[],
            ann_override="obf: mba(prob=100), bcf(prob=100,loop=1)",
            extra_opts=["-obf-default=mba(prob=10,depth=1,maxSites=5),bcf(prob=10,loop=1)"],
            expect_enabled=["mba", "bcf"],
            expect_order=["mba", "bcf"],
            expect_config={"mba": {"prob": "100", "depth": "1", "maxSites": "5"},
                           "bcf": {"prob": "100", "loop": "1"}},
            category="pass")

    # noobf wins over -obf-default. A sibling with no annotation is still
    # rewritten, which is what the IR gate checks. Dump-config has no
    # obf_target block, so the enabled-list check is off.
    reg.add(name="obf_default_noobf", passes=[],
            ann_override="noobf",
            extra_opts=["-obf-default=indbr(prob=100)"],
            src_override=_unit("noobf"),
            gates=["obf_default_optout"],
            no_config_check=True,
            category="pass")

    # obf: none is the same opt-out.
    reg.add(name="obf_default_none", passes=[],
            ann_override="obf: none",
            extra_opts=["-obf-default=indbr(prob=100)"],
            src_override=_unit("obf: none"),
            gates=["obf_default_optout"],
            no_config_check=True,
            category="pass")

    reg.add(name="obf_default_exclude", passes=[],
            ann_override="obf: ",
            extra_opts=["-obf-default=indbr(prob=100)", "-obf-exclude=skip_me"],
            src_override=_unit("obf: "),
            gates=["obf_default_excluded"],
            expect_enabled=["indbr"],
            category="pass")


    # Exact allow-list: only obf_target receives the global default. This is
    # the interface consumed by the metrics-based profile selector.
    reg.add(name="obf_default_include_exact", passes=[],
            ann_override="obf: ",
            extra_opts=["-obf-default=indbr(prob=100)",
                        "-obf-include=obf_target"],
            src_override=_unit("obf: "),
            gates=["obf_default_include"],
            expect_enabled=["indbr"],
            category="pass")

    # strenc is module-level and must run from -obf-default even though the
    # source annotation is empty. indbr/icall/indgv run on the same function.
    _INDIRECT = "strenc(minlen=4),indbr(prob=100),icall(prob=100),indgv(prob=100)"
    reg.add(name="obf_default_strenc_indirect", passes=[],
            ann_override="obf: ",
            extra_opts=[f"-obf-default={_INDIRECT}",
                        "--obf-ir-budget-multiplier=500"],
            src_override=_unit("obf: "),
            gates=["indirect_combo_markers"],
            expect_enabled=["strenc", "indbr", "icall", "indgv"],
            expect_order=["indbr", "icall", "indgv", "strenc"],
            category="pass")
