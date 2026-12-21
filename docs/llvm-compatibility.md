# LLVM API compatibility

`LLVMCompat.h` isolates the LLVM 23+ branch-instruction split and explicit pass
policy from the LLVM 21--22 API. The intended source-compatibility range is LLVM 21--24;
plugin binaries remain ABI-specific and each major must be built and tested separately.
Instruction insertion uses iterators, supported by both APIs.

Build the plugin against each LLVM installation separately; plugin binaries are
not ABI-compatible across LLVM versions. Exercise both conditional and
unconditional branches through arithmetic, flattening and VM regression cases.
Run `python3 utils/test_llvm_compat.py --compiler clang++ --plugin /path/to/Obfuscator.so`
with each matching compiler/plugin pair. The focused regression checks runtime
results, IR verification, and actual transformations for substitution, flattening,
and virtualisation on a loop with conditional branches and a switch. The full
runtime runner remains available for broader coverage.

## Target-specific eligibility

The target helper reads the module's DataLayout when available; the target
triple alone is not authoritative for pointer width or ABI alignment.

| Feature | AArch64 Android / ELF | x86-64 ELF | 32-bit ARM | Wasm / unknown |
|---|---|---|---|---|
| `vm` | Eligible with integral 64-bit AS0 and `indirectbr` | Same | Skipped (32-bit pointer) | Skipped unless capability support is added |
| `indbr` | Eligible with integral 64-bit AS0 | Same | Skipped (32-bit pointer) | Skipped unless capability support is added |
| `icall` | Eligible with integral 64-bit pointer cells | Same | Skipped (requires 64-bit pointers) | Skipped unless capability support is added |
| `indgv` | Pointer-typed resolver; target runtime coverage still required | Same caveat | No 64-bit integer-pointer guard in the pass | Runtime coverage required |
| `fmerge(dispatch=indirectbr)` | Capability-gated | Capability-gated | Capability-gated | Skipped |
| `fmerge(dispatch=switch)` | No `indirectbr` requirement | No `indirectbr` requirement | No `indirectbr` requirement | No `indirectbr` requirement |

This is a source-level eligibility matrix, not a claim of runtime certification.
Android NDK r30 / LLVM 21 AArch64 is the primary target. LTO/ThinLTO,
`-mbranch-protection=standard` (BTI/PAC), 32-bit Android, and non-ELF object
formats still require dedicated build and runtime coverage before being
advertised as fully supported.