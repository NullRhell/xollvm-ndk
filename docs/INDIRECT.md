# Indirect passes: indbr, icall, indgv

The three passes are independent implementations. They do not include, link, or use
`EncryptedPtrTable`, and they do not share a pointer pool, initializer, or guard.

## indbr — indirect basic-block branches

Converts eligible direct conditional and unconditional branches into `indirectbr`.
Each destination is encoded independently in a function-local stack cell using XOR.
The cell is written and read with volatile memory operations before the decoded
block address is passed to `indirectbr`.

- Scope: function-local only; `scope=module` is rejected.
- Skips EH/funclet edges and unsupported CFG edges.
- Splits critical edges before conversion when LLVM can do so safely.
- Requires integral 64-bit pointers; other targets are left unchanged.
- Uses stack storage, not a global table or global constructor.

## icall — indirect function calls

Each eligible direct `call` or `invoke` receives its own private scalar `i64`
relative-address cell. The initializer stores:

`encoded = (target_address - cell_address) + key`

At the call site, the pass performs a volatile load, removes the key, adds the
cell address, converts the result back to a function pointer, and replaces the
called operand. Each call site has a distinct cell and key.

- No `EncryptedPtrTable`, pointer array, runtime resolver, constructor, or guard.
- Requires integral 64-bit pointers.
- Only local-linkage or non-default-visibility targets are eligible. Imported,
  default-visible/preemptible, vararg, intrinsic, already-indirect, generated,
  inline-assembly, `musttail`, and `callbr` sites remain unchanged.
- `external=include` does not override ELF interposition/PIC safety.
- The implementation is always per-callsite; legacy `mode`, `cache`, and
  `scope` options do not select alternate backends.

This is obfuscation, not cryptography. A static analyst can recover the
relative-address arithmetic and key.

## indgv — indirect global references

Rewrites eligible references to global variables through a private resolver
created for the containing function. The resolver uses a switch over a constant
global ID and returns the corresponding global address. It is separate from
the call and branch passes; no pointer table or shared decoder is emitted.

- Scope: function-local only; `scope=module` is rejected.
- TLS, non-zero address spaces, compiler metadata, special sections, appending
  globals, and unsupported uses are skipped.
- PHI and constant-expression uses are materialized only where insertion is
  legal. EH-sensitive uses remain direct.
- The resolver is private, noinline, optnone, and nounwind.

## Compatibility and validation

The no-table implementations are intended for LLVM 21 / Android NDK r30,
AArch64. The build and runtime behavior must still be verified on the target
toolchain. Use `-obf-verbose` to inspect per-function conversion counts and
skip reasons.
