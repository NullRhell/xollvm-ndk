"""IR gates for automatic JNI entry-point selection."""

from __future__ import annotations

from typing import Optional

from . import register
from ._ir import extract_fn_body


@register("jni_entry_selection", needs="ir")
def jni_entry_selection(obf_ir: str) -> Optional[str]:
    selected = (
        "JNI_OnLoad",
        "JNI_OnUnload",
        "Java_com_example_Native_nativeFoo",
        "ANativeActivity_onCreate",
    )
    for name in selected:
        body = extract_fn_body(obf_ir, name) or ""
        if not body:
            return f"expected JNI entry function {name} is missing"
        if "indirectbr" not in body:
            return f"recognized JNI entry {name} did not receive the configured indbr pass"

    ordinary = extract_fn_body(obf_ir, "ordinary_worker") or ""
    if not ordinary:
        return "ordinary_worker fixture function is missing"
    if "indirectbr" in ordinary:
        return "ordinary_worker was transformed despite not being a JNI entry point"

    helper = extract_fn_body(obf_ir, "jni_helper") or ""
    if not helper:
        return "jni_helper fixture function is missing"
    if "indirectbr" in helper:
        return "jni_helper was transformed without the optional deep-callgraph policy"
    return None
