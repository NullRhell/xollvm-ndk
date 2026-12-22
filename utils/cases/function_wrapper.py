"""FunctionWrapper regression cases."""

from __future__ import annotations

import programs

from ._common import Registry, ann_specs, pass_spec


def register(reg: Registry, **_opts) -> None:
    primary = ann_specs([
        pass_spec("fw", {
            "prob": 100,
            "depth": 2,
            "external": "skip",
        })
    ])
    secondary = ann_specs([
        pass_spec("fw", {
            "prob": 100,
            "depth": 1,
            "external": "skip",
        })
    ])

    reg.add(
        name="rt_fw_per_function",
        passes=["fw"],
        ann_override=primary,
        src_override=programs.render(
            "fw.multi",
            annotation=primary,
            annotation_secondary=secondary,
        ),
        gates=["fw_per_function"],
        category="pass",
    )

    yes_ext = ann_specs([
        pass_spec("fw", {"prob": 100, "depth": 1, "external": "yes"}),
    ])
    reg.add(
        name="rt_fw_external_yes",
        passes=["fw"],
        ann_override=yes_ext,
        src_override=programs.render(
            "fw.multi",
            annotation=yes_ext,
            annotation_secondary=yes_ext,
        ),
        category="pass",
    )

    combined = ann_specs([
        pass_spec("fw", {"prob": 100, "depth": 1, "external": "skip"}),
        pass_spec("icall", {"prob": 100, "cache": 1}),
    ])
    reg.add(
        name="rt_fw_icall_composed",
        passes=["fw", "icall"],
        ann_override=combined,
        src_override=programs.render(
            "fw.multi",
            annotation=combined,
            annotation_secondary=combined,
        ),
        gates=["fw_icall_composed"],
        category="pass",
    )
