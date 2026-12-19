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
