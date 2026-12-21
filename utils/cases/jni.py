"""Automatic JNI entry-point selection tests."""

from __future__ import annotations

import programs

from ._common import Registry


def register(reg: Registry, **_opts) -> None:
    reg.add(
        name="jni_entry_auto_selection",
        passes=[],
        ann_override="obf: ",
        src_override=programs.render("default.jni_entry"),
        extra_opts=["-obf-jni-entry=indbr(prob=100)"],
        expect_enabled=["indbr"],
        expect_order=["indbr"],
        no_config_check=True,
        gates=["jni_entry_selection"],
        category="pass",
    )
