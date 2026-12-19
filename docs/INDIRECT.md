# Indirect passes (`indbr`, `icall`, `indgv`)

`indbr` and `indgv` use encrypted pointer tables. `icall` now defaults to a
per-function runtime resolver (`mode=resolver`); `mode=table` retains the legacy
encrypted pointer-table implementation. The passes share the indirect-site
selection keys (`prob`, `maxSites`, `level`, `scope`).

## PIC / Android arm64

For `icall(mode=resolver)`, a private generated resolver receives a compact
callee ID and returns the selected function address through a switch. The call
site invokes that resolver and then calls the returned pointer. With the
default `cache=1`, the resolver checks a per-callee cache using an atomic
acquire load; on a miss it selects the target and publishes it with an atomic
release store. Concurrent misses are safe because a given ID always maps to
the same immutable function address. Each transformed function owns its resolver, local ID map, and cache; no cache is shared between functions. The resolver call and atomic load remain
on cache hits; `cache=0` disables the cache and uses the switch on every call.
`scope=module` is not supported in resolver mode yet; use
`mode=table,scope=module` for the legacy module table.

For `icall(mode=table)`, the on-disk table is a private `[N x i64] zeroinitializer` (BSS). It is marked
externally initialized so LLVM does not treat those zeros as the runtime
value. A private `noinline` + `optnone` function, called at function entry,
materializes each pointer with `ptrtoint` and stores

```text
enc = (ptrtoint(target) - ptrtoint(table)) xor key
```

with a volatile store. Use sites volatile-load, xor the key, add the table
base, and `inttoptr`.

`ptrtoint` of a local symbol lowers to a PC-relative `ADRP`+`ADD`. An external
symbol lowers through the GOT. Neither is a dynamic text relocation, and the
table itself has no relocations, so `ld.lld` does not emit `DT_TEXTREL` for an
ELF64 `-fPIC` shared object. The offset is computed after load, so it stays
valid under ASLR for both local and external symbols.

`scope=module` uses one 4096-slot table per pass. Past that, the function gets
its own table. The module key is a private constant `i64`, not a pointer.

Example resolver configuration:

```c
__attribute__((annotate("obf: icall(mode=resolver,cache=1,prob=100)")))
uint32_t dispatch(uint32_t x);
```

Use `cache=0` to force the resolver to execute its target switch on every
call, or `mode=table,scope=module` to select the legacy module-wide table.

## Function-level isolation and external symbols

`icall` runs as a function pass. Every function is selected and configured independently; resolver mode creates a separate private resolver and cache for each transformed function. A function can use its own annotation to override `prob`, `maxSites`, `cache`, and `external` without changing sibling functions.

`external=include` (default) routes calls to external declarations through that function's resolver. It does **not** conceal the imported symbol: the resolver still contains a reference to the external function, and the symbol/relocation remains statically discoverable. `external=skip` leaves calls to external declarations as ordinary direct calls. API hiding/name hashing for imports such as `dlopen` and `dlsym` is not part of this pass.

## Function Wrapper pass (`fw`)

The separate `fw` pass is inspired by Hikari's FunctionWrapper. For each
selected call site it creates a chain of private, non-inlined forwarding
functions. The chain depth is configurable per annotated function. The wrapper
functions keep the original function type, calling convention, and ABI-relevant
return/parameter attributes. Varargs, `musttail`, inline assembly, intrinsics,
and calls with operand bundles are skipped.

`fw` is ordered after CFG-shaping passes and before `icall` / `vcall`. It does
not perform `dlopen`/`dlsym` lookup and does not hide imported API names;
external symbols remain ordinary linker-visible references.

## What each pass rewrites

| Pass | Rewrites | Leaves alone |
|---|---|---|
| `indbr` | `br` / conditional `br` | `switch`, `indirectbr`, branches in or into EH pads, `invoke` unwind edges |
| `icall` | direct `call` and `invoke` to a known function | intrinsics, inline asm, `musttail`, vararg, `llvm.*`, `__obf_*` / `__strenc*` / `__vm_*` |
| `indgv` | instruction uses of a global (PHI uses are materialized in the predecessor) | TLS, `llvm.*`, metadata sections, `strenc` buffers, non-zero address spaces, inline asm, EH pads |

`indbr` splits critical edges before the terminator becomes an `indirectbr`,
and every `blockaddress` it emits is listed as a destination of an `indirectbr`
in that function.

## Pipeline

- `indbr` after `bcf` / `split` / `flattening`, before `adec`. Conflicts with `vm`.
- `icall` after `flattening` and `vm` (same reason as `vcall`), before `vcall`.
- `indgv` after the CFG passes and before `vm`.

`-obf-default="indbr,icall,indgv,strenc"` enables them for a whole translation
unit. See [USER.md](USER.md).
