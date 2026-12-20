# Function Outline

`foutline` extracts selected non-entry basic blocks into private helper functions. It complements, rather than replaces, `fpart`: `fpart` extracts natural loops, while `foutline` targets individual basic blocks.

## Conservative eligibility

The first implementation is deliberately restricted to blocks that:
- are not the entry block, have no PHIs or address-taken label, and terminate in an ordinary `br` or `ret`;
- contain only scalar integer/floating-point inputs and outputs;
- contain no allocas, lifetime markers, EH constructs, `invoke`, `callbr`, `indirectbr`, `musttail`, inline assembly, operand bundles, varargs calls, or `returns_twice`;
- do not depend on coroutine, varargs, stack-frame, or stack-protector intrinsics.

Blocks using pointer inputs or outputs are intentionally skipped in this initial version. The generated helper receives `noinline` so the outlining boundary remains visible to later code generation. It is not a guarantee that a later LTO/linker optimization will preserve the boundary.

## Parameters

| Parameter | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 25 | 0–100 | Probability of outlining each eligible block. |
| `maxSites` | 2 | 0–128 | Maximum outlined blocks per function; 0 means unlimited. |
| `minInsts` | 4 | 3–4096 | Minimum instruction count in a candidate block. |
| `maxInsts` | 96 | `minInsts`–4096 | Maximum instruction count in a candidate block. |

Example:

```c
__attribute__((annotate("obf: foutline(prob=70,maxSites=2,minInsts=5,maxInsts=96)")))
int calculate(int a, int b, int c);
```

The pass runs after `fpart` and before BCF, flattening, indirect calls/branches, and VM. It is opt-in and should be validated at the target optimization level; every extracted block adds a real function call and may increase code size and latency.
