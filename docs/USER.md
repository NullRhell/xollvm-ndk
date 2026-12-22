# Guia do usuário

Este guia explica como ativar e configurar a pipeline de ofuscação, gerar relatórios JSON/HTML e investigar problemas de compatibilidade, correção e desempenho.

## Shuffle Operations

O pass `shuffle` reordena pares adjacentes de operações independentes dentro do mesmo basic block. Exemplo:

```cpp
__attribute__((annotate("obf: shuffle(prob=35,maxSites=32)")))
int calculate(unsigned a, unsigned b) {
    unsigned x = a + 7;
    unsigned y = b ^ 0x51;
    return (int)(x + y);
}
```

Opções: `prob=0..100` (padrão 35) e `maxSites=0..10000` (padrão 32; 0 = sem limite explícito). Também pode ser definido em `-obf-default`. O pass não atravessa instruções de memória, chamadas, efeitos colaterais, PHIs ou instruções de debug. Veja [o guia completo](SHUFFLE_OPERATIONS.md).

## Struct Access

O pass `structaccess` converte GEPs diretos e constantes de campos de structs em GEPs de byte-offset calculados pelo `DataLayout`. Exemplo de configuração: `structaccess(prob=70,maxSites=24)`. A primeira versão só altera GEPs `inbounds` com índices `{0, field}` constantes em address space 0; não altera layout ou ABI. Consulte [o guia completo](STRUCT_ACCESS.md).

## Basic Block Duplication

O pass experimental `bbdup` duplica blocos com branch simples e operações inteiras puras, redirecionando uma aresta de predecessor e replicando as entradas PHI necessárias nos sucessores. Exemplo: `bbdup(prob=25,maxSites=4)`. A primeira versão rejeita PHIs no bloco original, loops próprios, chamadas, stores, atomics, volatile, EH, indirectbr e usos externos arbitrários. Consulte [o guia completo](BASIC_BLOCK_DUPLICATION.md).

## Alias Access

O pass `aliasaccess` adiciona um slot de ponteiro local para redirecionar loads/stores diretos de allocas elegíveis. Exemplo: `aliasaccess(prob=60,maxSites=16)`. A primeira versão ignora ponteiros escapados, GEPs, intrínsecos de lifetime, acessos volatile/atomic e allocas dinâmicas. Consulte [o guia completo](ALIAS_ACCESS.md).

## Table of contents

- [Quick mental model](#quick-mental-model)
- [Configuration via annotations](#configuration-via-annotations)
  - [Grammar](#grammar)
  - [Pass IDs and aliases](#pass-ids-and-aliases)
  - [Parameter parsing rules](#parameter-parsing-rules)
  - [Multiple annotations and merging](#multiple-annotations-and-merging)
- [Running the obfuscator](#running-the-obfuscator)
  - [Using opt](#using-opt)
  - [Using clang](#using-clang)
  - [Diagnostic passes](#diagnostic-passes)
- [JNI Entry Protection](#jni-entry-protection)
- [Global command-line options](#global-command-line-options)
- [Binary watermark](#binary-watermark)
  - [Per-function watermark](#per-function-watermark)
- [Obfuscation reports](#obfuscation-reports)
  - [Enable report generation](#enable-report-generation)
  - [Generate the HTML viewer](#generate-the-html-viewer)
  - [Troubleshooting report rendering](#troubleshooting-report-rendering)
- [Pass reference](#pass-reference)
  - [constenc](#constenc)
  - [mba](#mba)
  - [substitution](#substitution)
  - [vcall](#vcall)
  - [foutline](#foutline)
  - [fw](#fw)
  - [indbr](#indbr)
  - [icall](#icall)
  - [indgv](#indgv)
  - [split](#split)
  - [sdiff](#sdiff)
  - [bcf](#bcf)
  - [flattening](#flattening)
  - [shield](#shield)
  - [adec](#adec)
  - [vm](#vm)
  - [strenc](#strenc)
- [Choosing an obfuscation strategy](#choosing-an-obfuscation-strategy)
- [Troubleshooting](#troubleshooting)

---

## Quick mental model

1. **You annotate** functions with `"obf: ..."` specs.
2. A module analysis parses all annotations into a cached map: `Function → ObfuscationConfig`.
3. The module entry pass `obfuscation` runs:
   - module-only work (`strenc`) if enabled anywhere in the module
   - a function driver that executes the **topologically sorted** function pipeline
4. Optional:
   - verification (`-obf-verify`)
   - metrics and reports

---

## Configuration via annotations

### Grammar

In C/C++ the common pattern is:

```c
__attribute__((annotate("obf: <spec>")))
```

Where `<spec>` is a comma-separated list of pass specifications:

```
<spec>     := <passSpec> ( "," <passSpec> )*
<passSpec> := <passName> [ "(" <params> ")" ]
<params>   := <kv> ( "," <kv> )*
<kv>       := <key> "=" <value>
```

Example:

```c
__attribute__((annotate("obf: mba(prob=70,maxDepth=3), bcf(prob=40,loop=1), flattening(minBlocks=3,maxBlocks=120)")))
```

In C++ you can also use the attribute syntax:

```cpp
[[clang::annotate("obf: mba(prob=60), bcf(prob=25)")]]
```

### Pass IDs and aliases

| Category | Canonical ID | Accepted aliases |
|---|---|---|
| Expression / data-flow | `constenc` | `cenc`, `numenc` |
| Expression / data-flow | `mba` | — |
| Expression / data-flow | `substitution` | `sub` |
| Expression / data-flow | `sdiff` | — |
| Function structure | `foutline` | `function-outline`, `functionoutline`, `outline` |
| Call hardening | `vcall` | — |
| Call indirection | `fw` | `functionwrapper`, `function-wrapper`, `funcwrap` |
| CFG | `indbr` | `ibr`, `indirectbr`, `indirect-br` |
| Ocultação de chamadas | `icall` | `callhiding`, `call-hiding`, `callhide`, `indirectcall`, `indirect-call` |
| Data | `indgv` | `indirectgv`, `indirect-global`, `gvind` |
| CFG | `split` | — |
| CFG | `bcf` | — |
| CFG | `flattening` | `fla` |
| Post-hardening | `shield` | `antiopt`, `anti-opt` |
| Post-hardening | `adec` | `anti-decompiler`, `antidecompiler` |
| Virtualisation | `vm` | `virtualize`, `virt` |
| Module-only | `strenc` | — |
| Post-hardening | `watermark` | `wm`, `mark` |

Aliases are case-insensitive. Canonical IDs in reports and manifests are always the canonical form.

> [!NOTE]
> The pipeline driver enforces a stable ordering between passes via topological sort, regardless
> of annotation order. See [Choosing an obfuscation strategy](#choosing-an-obfuscation-strategy)
> for the effective execution order.

> [!NOTE]
> An internal `aes_stub` module pass also exists. It is **not user-callable** via annotations —
> it is auto-linked when `strenc` or `vm` (with `encBytecode=1`) is enabled, and embeds the shared
> `__obf_aes_ctr_decrypt` runtime into the module. You do not need to mention it in `obf:` specs.

### Parameter parsing rules

- Keys are `[A-Za-z0-9_]` (no dashes).
- Values can be:
  - unquoted: `maxSites=200`
  - quoted: `tag="hello world"`
- Whitespace around tokens is ignored.
- For most boolean knobs, use `0` / `1`. Some passes also accept `true/false/yes/no/on/off`.

### Multiple annotations and merging

If the same function carries multiple `obf:` annotations, configs are merged:

- Pass enablement is **additive**.
- Parameters are **overridden** by later annotations (last wins).
- Pass ordering is resolved after merging, so stacking annotations is safe.

```c
// Enable mba from one annotation, bcf from another — both will run.
__attribute__((annotate("obf: mba(prob=60)")))
__attribute__((annotate("obf: bcf(prob=30)")))
int fn(int x) { return x; }
```

---

## Running the obfuscator

### Using opt

```bash
# 1) Compile to IR
clang -S -emit-llvm -O0 -g test.c -o test.ll

# 2) Run the module entry pass
opt -passes=obfuscation -S test.ll -o test.obf.ll \
  -obf-seed=1 -obf-deterministic -obf-verify

# 3) Compile obfuscated IR to native
clang test.obf.ll -O2 -o test.obf
```

### Using clang (in-compiler, no opt round-trip)

The obfuscator can run inside a normal clang compile via an extension point,
gated by the default-off `-enable-obfuscation` flag. This works with both the
`clang` and `clang-cl` drivers, so it drops into existing build systems
(MSBuild/Visual Studio, CMake, Make) that call clang per translation unit.

```bash
# clang driver
clang test.c -O2 \
  -mllvm -enable-obfuscation \
  -mllvm -obf-seed=1 \
  -mllvm -obf-deterministic \
  -o test.obf
```

```powershell
# clang-cl driver (MSVC-style; forward LLVM flags with /clang:)
clang-cl /O2 /c test.cpp `
  /clang:-mllvm /clang:-enable-obfuscation `
  /clang:-mllvm /clang:-obf-seed=1 `
  /clang:-mllvm /clang:-obf-deterministic `
  /Fotest.obj
```

Without `-obf-default` or `-obf-all`, only functions carrying an `obf:` annotation
are transformed. `-obf-default` applies a spec to every eligible function in the
translation unit (see below); `noobf` / `obf: none` opts a function out. Do not
combine this with a separate `opt -passes=obfuscation` step on the same IR (it
would run twice).

**Visual Studio / MSBuild:** set the project's compiler to xollvm's `clang-cl`
(LLVM toolset), then add the `/clang:-mllvm /clang:-enable-obfuscation` options
(plus any seed flags) to C/C++ → Command Line → Additional Options.

### Diagnostic passes

These are useful when debugging config resolution or measuring impact:

```bash
# Print resolved per-function config and computed seeds
opt -passes=obf-dump-config -S test.ll -o /dev/null -obf-verbose -obf-seed=1

# Emit JSONL metrics per function (instruction counts, cyclomatic complexity, etc.)
opt -passes=obf-metrics -S test.ll -o /dev/null > metrics.jsonl
```

---

## Ocultação de chamadas (Call Hiding)

`icall` converte chamadas diretas elegíveis em chamadas indiretas. Cada callsite
tem uma célula escalar privada com endereço relativo e chave individual. Não há
resolver runtime, tabela compartilhada, array de ponteiros, inicializador ou guard.

A conversão exige ponteiros integrais de 64 bits e destinos com linkage local
ou visibilidade ELF não-default. Imports, símbolos default-visible/preemptíveis,
varargs, intrinsics, chamadas já indiretas, `musttail`, `callbr`, inline assembly
e helpers gerados permanecem inalterados. `external=include` não contorna as
restrições de PIC/interposição. Os parâmetros legados `mode`, `cache` e
`scope` não selecionam backends alternativos.

`callhiding` é um alias de `icall`; `vcall` continua sendo um pass separado
para chamadas virtuais C++ e despacho de vtables.

Exemplo:

```cpp
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("callhiding(prob=100,maxSites=16)")
int calcular(int x) {
    return etapa_a(x) + etapa_b(x);
}
```


## JNI Entry Protection

JNI entry protection is opt-in and reuses the normal per-function driver. It recognizes
these exact exported symbol patterns:

- `JNI_OnLoad`
- `JNI_OnUnload`
- `Java_*` (name-based JNI exports)
- `ANativeActivity_onCreate`

Example with `opt`:

```bash
opt -passes=obfuscation -obf-jni-entry="icall,indbr,indgv,constenc" input.ll -S -o output.ll
```

Example forwarded through the clang driver:

```bash
clang source.cpp -O2 -mllvm -enable-obfuscation \
  -mllvm -obf-jni-entry=icall,indbr,indgv,constenc -c -o source.o
```

The option value is a normal comma-separated obfuscation specification. An empty value
(disabled by default) preserves the previous behavior. Existing `noobf` annotations, `-obf-exclude`, `-obf-include`, and `-obf-all`
retain their existing precedence. The merged function config from `-obf-default`
and explicit annotations overrides the JNI policy for matching pass parameters. The
function driver's normal pass ordering, size limits, IR budget, reporting and verification
remain in force.

This first version selects entry points by symbol name only. It does **not** infer function
pointers stored in `JNINativeMethod` arrays, discover arbitrary `RegisterNatives` targets,
or recursively obfuscate helper callees. Those require separate, explicit call-graph and
registration-table analysis. It also does not rename exports, change JNI signatures,
rewrite `JNIEnv` calls, or modify the registration ABI.

Prefer testing with `-obf-verify` and a real Android NDK r30 AArch64 link/runtime test.
Some passes intentionally skip unsupported EH, naked, varargs, preemptible or other
special-case IR; a recognized entry point does not override those pass-level safety filters.

---

## Global command-line options

### Core

| Option | Default | Meaning |
|---|---:|---|
| `-obf-seed=<N>` | 0 | Base seed. Non-zero makes all runs reproducible. |
| `-obf-deterministic` | off | When seed is 0: derive module seed from module identifier hash (otherwise uses `random_device`). |
| `-obf-verify` | off | Run IR verification before/after each obfuscation stage. |
| `-obf-verbose` | off | Print extra info (parsing, skips, budgets, pipeline order, etc.). |
| `-obf-watermark=<text>` | empty | Embed a decompiler-visible ASCII watermark in the module; empty disables the module marker. Also supplies the default text for `obf: watermark` when the annotation omits `text=` / `msg=` / `value=`. |
| `-obf-max-function-insts=<N>` | 0 (off) | Skip functions larger than N instructions. |
| `-obf-max-function-blocks=<N>` | 0 (off) | Skip functions larger than N basic blocks. |
| `-obf-max-loop-depth=<N>` | 0 (off) | Skip functions whose loop nesting depth exceeds N. |
| `-obf-default=<spec>` | empty (off) | Apply `<spec>` to every eligible defined function. Same grammar as an `obf:` annotation, with or without the `obf:` prefix. Explicit `obf:` annotations merge on top (their params win). Empty preserves annotation-only behaviour. |
| `-obf-exclude=<substrs>` | empty | Comma-separated substrings of the linkage name. Matching functions do not receive `-obf-default`. Explicit `obf:` annotations on them are still honored. |
| `-obf-all=<spec>` | empty (off) | Replace annotations entirely with `<spec>` (does not merge). Takes precedence over `-obf-default`. |

### Whole translation unit (`-obf-default`)

```bash
clang -O2 file.c -mllvm -enable-obfuscation \
  -mllvm -obf-default='mba,bcf,indbr,icall,indgv,strenc' \
  -mllvm -obf-exclude='Java_,_GLOBAL__' \
  -mllvm -obf-seed=1
```

`-obf-default` is off when empty, so existing annotation-only builds are unchanged.
The spec is parsed by the same annotation parser as `obf: ...`. Both of these
are accepted:

```text
-obf-default=mba(prob=70),bcf,strenc
-obf-default=obf: mba(prob=70),bcf,strenc
```

What receives the spec:

- Every defined function in the translation unit, except declarations, LLVM
  intrinsics, compiler-generated initializers (`__cxx_global*`, `_GLOBAL__*`),
  and obfuscator helpers (`__obf_*`, `__strenc*`, `__vm_*`, `adec.*`, functions
  marked `obf-generated`). Naked functions do not receive the default (an
  explicit `obf:` annotation on a naked function is left as written).
- The usual size caps still apply (`-obf-max-function-insts`,
  `-obf-max-function-blocks`, `-obf-max-loop-depth`, and the IR budget). A
  function over a cap is skipped the same way an annotated function would be.
- Module passes in the spec, notably `strenc`, run even when no function in
  the file has a source annotation.

Opt out of a single function:

```c
__attribute__((annotate("noobf")))
int logging_only(int x) { return x; }

__attribute__((annotate("obf: none")))
int also_plain(int x) { return x; }
```

`noobf` and `obf: none` suppress both `-obf-default` and any other `obf:` passes
on that function.

Merge: a function that also has an explicit `obf:` annotation starts from the
default and then applies the annotation. Passes only in the annotation are
added. For a pass named in both, the annotation's parameters replace the
default's (per key). `-obf-exclude` drops the default for matching linkage
names but does not strip an explicit `obf:` annotation.

`-obf-all` is the older switch. It **replaces** annotations instead of merging,
and it wins when both are set. Prefer `-obf-default` for new builds.

`-obf-exclude` matches substrings of the IR linkage name, not the demangled
C++ name. `Java_` catches JNI entry points. A mangled `std::` symbol does not
contain the text `std::`; use a mangled substring, or `extern "C"` and exclude
that name.

### IR budget

| Option | Default | Meaning |
|---|---:|---|
| `-obf-ir-budget-multiplier=<N>` | 50 | Budget limit = `insts_before × N` (clamped by `-obf-ir-budget-max`). 0 = unlimited. |
| `-obf-ir-budget-max=<N>` | 0 (off) | Absolute IR instruction ceiling per function. 0 = no hard cap. |

The multiplier limit is **advisory**: budget-aware passes self-throttle toward it, and the
driver skips remaining passes once it is already exceeded before a pass runs. The hard cap
(`-obf-ir-budget-max`, or the `budgetMax=` annotation token) is a **hard guarantee**: when a
single pass expands a function past the cap, the driver **rolls that function back** to its
pre-pass body (snapshot/restore) and records the pass as skipped with reason `budget_rollback`.
This stops a non-throttling or pathological pass (e.g. flattening on a nasty CFG) from ever
shipping a function larger than the cap. With no hard cap set (the default) no snapshot is
taken and output is unchanged.

> [!NOTE]
> Budgets can be set **globally** via the command-line options above, or **per function** via
> annotation tokens: `budget=<N>` / `budgetMultiplier=<N>` (the multiplier) and `budgetMax=<N>`
> (the hard cap). Per-function annotation values override the global CLI defaults for that
> function; the last annotation to set a given field wins.

### Pipeline ordering overrides

| Option | Default | Meaning |
|---|---:|---|
| `-obf-pipeline-ordering=<csv>` | "" | Explicit comma-separated pipeline order (e.g. `mba,split,bcf,flattening`). Listed passes run first in this order; remaining enabled passes are appended in topological order. Unknown names are fatal. |
| `-obf-pipeline-ordering-ann` | off | Use the per-function annotation order verbatim instead of topological sort. Ignored when `-obf-pipeline-ordering` is set. |

The default is topological sort with conflict enforcement (e.g. `vm` + `flattening` rejected).
Both override modes still run conflict checks.

### Seed manifest

| Option | Default | Meaning |
|---|---:|---|
| `-obf-seed-manifest=<path>` | "" | Write a JSON seed manifest (base/module/function/pass seeds) to stderr if set to `-`, else to the given path. |
| `-obf-seed-manifest-md` | off | Also emit per-pass seed manifest into LLVM IR metadata (`obf.seed.manifest.<passId>`). |

### Debug info

| Option | Default | Meaning |
|---|---:|---|
| `-obf-strip-debug` | off | Strip debug metadata from obfuscated functions only. |
| `-obf-debug-synthetic` | on | Assign synthetic line-0 debug locations to obfuscation-inserted instructions so source steppers do not jump erratically. |

### Shield auto-enable

| Option | Default | Meaning |
|---|---:|---|
| `-obf-shield-auto` | off | Auto-enable `shield` with default knobs for any function that has any obfuscation pass annotated but no explicit `shield(...)` token. Explicit `shield(...)` annotations are always honored regardless of this flag. |

### Binary Watermarking

O watermark é aplicado **depois do link**, por uma ferramenta separada que adiciona a seção `.xollvm` ao executável ou à biblioteca:

```bash
python3 utils/binary_watermark.py embed build/libapp.so \\
  --id "com.exemplo.app:1.4.2:build-2026-001" \\
  --project "MeuAplicativo" --version "1.4.2"

python3 utils/binary_watermark.py verify build/libapp.so
```

A ferramenta usa `llvm-objcopy` (preferencial) ou `objcopy` compatível. Não existe uma flag `-obf-watermark` no Clang. O watermark é identificador forense leve, não assinatura digital nem prova inviolável de autoria. Consulte [Binary Watermarking](BINARY_WATERMARKING.md).

### Reports

| Option | Default | Meaning |
|---|---:|---|
| `-obf-report-dir=<dir>` | "" | Emit report artifacts (CFG DOT files, JSON) into this directory. |
| `-obf-report-json=<path>` | "" | Write report JSON to this path (`-` = stdout). |

### Anti-decompiler (`adec`) tuning

| Option | Default | Meaning |
|---|---:|---|
| `-adec-gadgets-file=<paths>` | "" | Comma-separated JSON gadget files merged into the global pool. |
| `-adec-disable-builtin-gadgets` | off | Drop compile-time built-in gadget tables; use only user files / annotations. |
| `-adec-clobbers-x86=<csv>` | (built-in) | Override default inline-asm clobber list for x86_64. Comma-separated short register names. |
| `-adec-clobbers-aarch64=<csv>` | (empty) | Override default inline-asm clobber list for aarch64. |
| `-adec-techniques=<csv>` | "" (all) | Whitelist of technique names (`asmGadgets,indirectBr,deadDecoy,stackPollution,callTrampoline,aliasConfusion,fakeLoop,rdtscStretch,constLaunder`). |
| `-adec-categories=<csv>` | "" (all) | Gadget category filter (`anti-disasm,anti-trace,desync,...`). |
| `-adec-budget-split=<key:pct,...>` | (defaults) | Per-technique budget percent split. Keys: `asm,ibr,decoy,call,alias,loop,rdtsc,clndr`. |
| `-adec-prefix=<name>` | `adec` | IR-name prefix for adec artifacts. Override with per-build random value to defeat signature scans against canonical `adec.*` names. |
| `-adec-randomize-consts` | off | Replace hard-coded decoy payload constants with RNG values. |

> [!NOTE]
> Per-function annotation parameters (`adec(gadgets="path",techniques="...",categories="...",asmInline="A;B;C")`)
> override the CLI flags above when both are present.

---

## Binary watermark

Adicione uma mensagem visível ao binário durante o passe de módulo:

```bash
clang app.cpp -O2 \
  -mllvm -enable-obfuscation \
  -mllvm -obf-watermark="ARCHAIC | MeuProduto | Build 42" \
  -o app
```

O valor aceita até 4096 bytes ASCII imprimíveis, tabulações e quebras de linha. A mensagem é referenciada por uma função âncora preservada e por um construtor de módulo. Isso cria uma referência útil em ferramentas de análise, mas adiciona uma chamada e uma leitura de byte na inicialização. Não é uma assinatura digital. Para o modo pós-link, veja [Binary Watermarking](BINARY_WATERMARKING.md).

### Per-function watermark

O pass `watermark` grava um texto em claro **dentro da função anotada**. No IDA/Ghidra a string aparece no pseudocódigo e nas xrefs daquela função, mesmo com `-O2`/`-O3`, LTO e `strip`.

```c
__attribute__((annotate("obf: watermark(text=\"Protected by Yan\")")))
int licensed(int key) { return key ^ 0x51; }

__attribute__((annotate("obf: watermark")))
int licensed_default(int key) { return key + 1; }
```

```bash
clang app.c -O2 -fpass-plugin=Obfuscator.so \
  -mllvm -enable-obfuscation \
  -mllvm -obf-watermark="ARCHAIC | MeuProduto" \
  -o app

clang app.c -O2 -fpass-plugin=Obfuscator.so \
  -mllvm -enable-obfuscation \
  -mllvm -obf-default='watermark' \
  -mllvm -obf-watermark="ARCHAIC | MeuProduto" \
  -o app
```

`watermark(text=...)` aceita `msg=` e `value=` como aliases. Texto com espaços deve ir entre aspas (`text="Protected by Yan"`) ou sem espaços (`text=Protected_by_Yan`). Sem `text=` o pass usa `-obf-watermark`. Se os dois estiverem vazios, o pass avisa e ignora a função em vez de abortar.

O pass corre no fim do pipeline da função (depois de `flattening`, `vm`, `icall`, `indbr`, `indgv`, `shield` e `adec`). A âncora é um store volatile do ponteiro da string num slot local, equivalente a `volatile const char *wm = "..."`. `strenc` e `indgv` ignoram os globais marcados com `obf.watermark`. Funções sem a anotação (e sem `-obf-default` contendo `watermark`) não recebem a âncora.

## Obfuscation reports

The report system is designed for **debugging and troubleshooting**: it helps you understand
*what changed*, *where it changed*, and *which pass caused it*.

### Enable report generation

Run `opt` with a report directory and a fixed seed:

```bash
opt -passes=obfuscation -S test.ll -o test.obf.ll \
  -obf-seed=1 -obf-deterministic \
  -obf-report-dir=obf_report
```

This produces:

- `obf_report/obf_report.json` — machine-readable obfuscation map
- `obf_report/cfg/<fn>/before.dot` — CFG before any pass
- `obf_report/cfg/<fn>/after.dot` — CFG after all passes
- `obf_report/cfg/<fn>/per_pass/<passId>/after.dot` — CFG after each pass
- `obf_report/cfg/<fn>/per_pass/<passId>/diff.dot` — optional diff overlay

### Generate the HTML viewer

```bash
python llvm/utils/obfuscator/obf_report_html.py \
  --json obf_report/obf_report.json \
  --out  obf_report/obf_report.html \
  --renderer dot
```

Open `obf_report.html` in your browser. The viewer provides per-function views with:

- pass-by-pass instruction count deltas
- CFG before/after
- per-pass diff overlays
- difficulty score (cyclomatic complexity, opaque predicate count, MBA depth, etc.)

### Troubleshooting report rendering

- **Prefer `--renderer dot`** and install **Graphviz** so `dot` / `dot.exe` is in `PATH`.
  This renders graphs offline as inline SVG without any CDN or WASM dependencies.
- **`--renderer wasm`** requires the HTML to be served via HTTP:

```bash
python -m http.server 8000 --directory obf_report
# Then open http://localhost:8000/obf_report.html
```

- **`--renderer text`** produces metadata tables only (no graphs) and works anywhere.

---

## Pass reference

All parameters are optional; unspecified parameters use their defaults.

The structural passes below are illustrated on a single 18-block sample function
(`obf_target`), rendered straight from the obfuscator's own CFG report
([`utils/cfg_svg.py`](../utils/cfg_svg.py)). Each *after* graph accents the blocks the
pass **injected** (cyan) versus the original blocks (indigo). This is the shared baseline:

<p align="center">
  <img src="img/cfg_before.svg" alt="Baseline CFG of obf_target — 18 blocks" width="360">
</p>

---

### constenc

Numeric constant encryption for scalar integer and floating-point immediates.

Replaces selected constant *operands* of instructions with runtime computations that produce
the same value but are opaque to the optimizer — each is routed through a per-function volatile
anchor, so `-O2` / constant-propagation cannot fold the original constant back. The complement of
[`strenc`](#strenc) (which hides string literals): `constenc` hides the magic numbers, keys, and
thresholds that would otherwise sit in the IR and binary as plain immediates.

Runs **first** in the pipeline, so later passes (`mba`, `substitution`, `bcf`, …) further bury the
materialization arithmetic.

Constants that **must** stay literal are skipped automatically: `switch` case values, `getelementptr`
indices, intrinsic and inline-asm immediate operands (`immarg` / `"i"`/`"n"` constraints), `phi`
incoming values, and EH-funclet operands. Supported widths: integer `1..32` and `64`, plus `float`
and `double`. Trivial small-magnitude constants (below `minAbs`) are left alone.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 60 | 0–100 | Probability (%) to encode a candidate constant site. |
| `maxSites` | 200 | 1–100000 | Cap on encoded constants per function (also budget-throttled). |
| `minAbs` | 2 | ≥ 0 | Skip constants whose magnitude is below this (e.g. `0`/`1`/`-1`). |
| `encInt` | 1 | 0/1 | Encode integer constants. |
| `encFP` | 1 | 0/1 | Encode `float`/`double` constants. |
| `wrapMBA` | 0 | 0/1 | Route materialized constants through MBA (linear inflation). |

Example:

```c
__attribute__((annotate("obf: constenc(prob=100,minAbs=4,encFP=0)")))
```

---

### mba

Mixed Boolean/Arithmetic obfuscation for integer expressions.

Rewrites integer add/sub/and/or/xor and similar instructions as semantically equivalent MBA
expressions. The default `strategy=advanced` retains recursive rewrites, runtime-zero inflation,
optional nonlinear terms, and layered expansion. The explicit `strategy=linear` mode implements a
Polaris-style linear MBA path for bitwise AND/OR/XOR only: it selects one of the existing exact
algebraic identities per site and does not create a noise slot or append runtime-zero terms.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `preset` | — | light\|medium\|high\|max | Knob bundle applied before explicit keys (which override it). See below. |
| `strategy` | `advanced` | `advanced` / `linear` | Select the advanced pipeline or the pure linear bitwise rewrite path. |
| `prob` | 40 | 0–100 | Probability (%) to transform a candidate site. |
| `maxDepth` | 3 | 1–10 | Maximum recursive depth for MBA expansion. |
| `maxSites` | 120 | 1–5000 | Cap on number of transformed sites per function. |
| `linearTermsMin` | 6 | 1–64 | Minimum number of linear "zero-sum" terms to inject. |
| `linearTermsMax` | 10 | 1–96 | Maximum number of linear terms (must be ≥ `linearTermsMin`). |
| `enableNonLinear` | 1 | 0/1 | Enable nonlinear zero-addends (mul/urem based). |
| `nonLinearWeight` / `nonLinearProb` | 20 | 0–100 | Weight/probability for nonlinear components per site. |
| `enableLayered` | 1 | 0/1 | Enable layered MBA windowing. |
| `layeredWindow` | 48 | 0–256 | Sliding window size for layered MBA. |
| `layeredBudget` | 1 | 0–32 | Max layered expansions per transformed site. |
| `inputZero` | 0 | 0/1 | Inject memory-free, input-derived nonlinear runtime zeros. |
| `inputZeroReplace` | 0 | 0/1 | With `inputZero`, drop the noise-slot inflation and use input-derived zeros only. |
| `inputZeroCount` | 1 | 1–8 | Input-derived zero forms emitted per site. |
| `inputZeroWeight` | 40 | 0–100 | Probability (%) to inject input-derived zeros per site. |
| `sle` | 0 | 0/1 | Inject SLE-pool nonlinear runtime zeros (adds per-form structural diversity). |
| `sleReplace` | 0 | 0/1 | With `sle`, drop the noise-slot inflation and use SLE zeros only. |
| `sleCount` | 1 | 1–8 | SLE pool forms emitted per site. |
| `sleWeight` | 40 | 0–100 | Probability (%) to inject SLE zeros per site. |

Example:

```c
__attribute__((annotate("obf: mba(prob=70,maxDepth=3,maxSites=80)")))
```

**Linear MBA without runtime noise:**

```c
__attribute__((annotate("obf: mba(strategy=linear,prob=100,maxSites=32)")))
uint32_t mask(uint32_t a, uint32_t b) {
    return a & b;
}
```

This mode considers only integer `and`, `or` and `xor` instructions. It uses the three algebraic
spellings already present in `MbaUtils`; `prob` and `maxSites` remain active, while recursive depth,
noise-slot inflation, SLE, input-derived zeros and layered expansion are bypassed. It is a focused,
lower-overhead transform, not a stronger replacement for the advanced strategy.

Before:
![No transform](img/hexray_no_transform.png)

After:
![MBA under HexRays](img/mba.png)

#### Presets

`preset` bundles the knobs into one tier (any explicit key overrides it), the same convention as
the `vm` pass:

| Preset | What it sets | Cost | Resists |
|---|---|---|---|
| `light` | basic rewriting, no inflation | lowest | weak |
| `medium` | noise-slot inflation (nonlinear + layered) — historical default | medium | SMT (fragile under `-O2`) |
| `high` | **memory-free SLE zeros replacing the noise slot** — recommended | ~same as medium | SMT + linear-MBA, survives `-O2` |
| `max` | noise-slot inflation + SLE + input-derived zeros stacked | highest | SMT + linear-MBA, survives `-O2` |

```c
__attribute__((annotate("obf: mba(preset=high)")))            // recommended
__attribute__((annotate("obf: mba(preset=max, prob=60)")))    // max, but override prob
```

#### Memory-free hardening (recommended)

By default, MBA inflation leans on a per-function volatile noise slot. That slot's zero folds
away under an analyst's own `-O2` (intra-block store-forwarding), and the plain linear terms fall
to SMT and linear-MBA simplifiers. Two opt-in modes replace it with **memory-free, nonlinear**
runtime zeros that survive `-O2` and resist both a general SMT solver and a dedicated linear-MBA
simplifier:

- `inputZero` — a small fixed set of input-derived, nonlinear-lifted zeros.
- `sle` — a large, swappable pool of synthesized forms, adding per-form structural diversity.

Recommended (strongest per cost):

```c
__attribute__((annotate("obf: mba(sle=1,sleReplace=1,sleCount=1)")))
```

Raise `sleCount` / `sleWeight`, or combine `inputZero` and `sle`, for more layering at higher
runtime cost.

**Regenerating the SLE pool without rebuilding.** The pool loads at runtime from the file named by
`$XOLLVM_SLE_POOL`, falling back to a compiled-in default. Regenerate and point at it — no LLVM or
obfuscator rebuild required:

```sh
python utils/mba_sle_gen.py --n 256 --out my_pool.txt   # mints + vets a fresh pool
export XOLLVM_SLE_POOL=$PWD/my_pool.txt                  # next opt/clang run uses it
```

`utils/mba_sle_verify.py` re-checks that a pool file is all exact runtime zeros.

---

### substitution

Instruction substitution and diversification — replaces individual instructions with
semantically equivalent (but structurally different) idiom sequences.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 50 | 0–100 | Probability (%) to substitute at a candidate site. |
| `loop` | 1 | 1–10 | Number of substitution rounds. |
| `maxSites` / `max` / `sites` | 0 | 0–100000 | Cap on number of substituted sites (0 = auto). |

Example:

```c
__attribute__((annotate("obf: substitution(loop=2,maxSites=250)")))
```

---

### vcall

Virtualises selected direct calls via synthetic vtables and indirection layers.

Each transformed call site looks up the target through a generated table, with optional decoy
entries and per-callsite index-expression variation.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 30 | 0–100 | Probability (%) to virtualise an eligible call site. |
| `maxSites` / `max` / `sites` | 0 | 0–100000 | Cap on number of call sites (0 = auto). |
| `opaqueVTableNames` | 1 | 0/1 | Use hash-based naming for generated globals. |
| `addDecoyEntries` | 1 | 0/1 | Add decoy vtable entries pointing to safe stubs. |
| `decoyMin` | 2 | 0–64 | Minimum decoy entries per table. |
| `decoyMax` | 4 | 0–64 | Maximum decoy entries per table (must be ≥ `decoyMin`). |
| `varyIndexPerCallsite` | 1 | 0/1 | Vary the index expression per call site. |
| `indexStrength` | 2 | 0–3 | Index obfuscation strength level. |
| `mergeVTables` | 0 | 0/1 | Opt-in vtable merging across compatible callees (experimental). |
| `encryptTable` / `encTable` | 0 | 0/1 | Encrypt vtable entries, filled at runtime by a ctor (non-merged only). |

Example:

```c
__attribute__((annotate("obf: vcall(prob=35,indexStrength=2,decoyMin=2,decoyMax=6)")))
```

---

### foutline

Extracts selected non-entry basic blocks into private helper functions. This is different
from `fpart`, which extracts natural loops. The first version only outlines simple unconditional-branch/return blocks with no PHIs
or allocas inside the block. Scalar pointers may cross the boundary only when they reference
static entry-block allocas in the normal alloca address space and are not marked `swifterror`
or `inalloca`. Other pointer inputs and all pointer outputs are rejected. The pass also skips
EH regions, `invoke`, `callbr`, `indirectbr`, `musttail`, inline assembly, operand bundles,
varargs, stack-sensitive intrinsics, and `returns_twice`.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 25 | 0–100 | Probability (%) for each eligible block. |
| `maxSites` | 2 | 0–128 | Outlined blocks per function (0 = unlimited). |
| `minInsts` | 4 | 3–4096 | Minimum instructions in a candidate block. |
| `maxInsts` | 96 | `minInsts`–4096 | Maximum instructions in a candidate block. |

Example:

```c
__attribute__((annotate("obf: foutline(prob=70,maxSites=2,minInsts=5,maxInsts=96)")))
```

Outlined helpers receive `noinline`, but LTO and the linker may still affect the final
binary boundary. Every extraction introduces a real call, so avoid hot paths and measure
runtime cost. See [Function Outline](FUNCTION_OUTLINE.md) for the eligibility rules.

Runs after `fpart` and before BCF, flattening, indirect calls/branches, and VM.

---

### fw

Adds one or more private forwarding wrappers to selected direct call sites.
Each annotated caller is processed independently: its own `prob`, `maxSites`,
`depth`, and `external` settings produce a separate set of wrapper functions.
The wrappers preserve the call's function type, calling convention, return and
parameter ABI attributes. `invoke` call sites retain their original unwind edge.

The pass intentionally skips `musttail`, varargs, inline assembly, `callbr`,
operand-bundle calls, `returns_twice`, and calls using `inalloca`,
`preallocated`, or `swifterror` parameters. These cases need special ABI or
runtime handling and are not safe to forward generically.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 30 | 0–100 | Probability (%) for each eligible call site. |
| `maxSites` | 0 | 0–100000 | Maximum wrappers' call sites per function (0 = no cap). |
| `depth` / `times` | 1 | 1–4 | Number of forwarding layers per selected call site. |
| `external` | `skip` | `skip` / `include` | Whether calls to external declarations are wrapped. |

`external=include` adds a wrapper around an imported call; it does **not** hide
the imported symbol or remove the dependency from the ELF dynamic symbol table.
Use this pass selectively: every layer adds a real call/return boundary, code
size, and runtime overhead. It is not recommended for hot paths.

Example:

```c
__attribute__((annotate("obf: fw(prob=35,depth=2,maxSites=12,external=skip)")))
uint32_t dispatch(uint32_t x);
```

Runs after `fpart` and `flattening`, before `vm`, `icall`, and `vcall`.
Generated wrapper bodies are marked `obf-generated` and are not recursively
processed by other function passes.

---

### indbr

Converts eligible conditional and unconditional branches into `indirectbr`.
Each destination gets an `alloca i64` cell. The mask is derived at runtime
from the cell address and a per-edge salt; volatile store/load operations
preserve the encoded value across ordinary optimization.

The pass rejects EH/funclet sources and destinations, explicit EH terminators,
unreachable blocks/destinations and blocks absent from the DominatorTree.
Critical edges are split before conversion. Any CFG mutation invalidates
DominatorTree/LoopInfo analyses, including a partial split followed by a skip.

| Key | Default | Meaning |
|---|---:|---|
| `prob` | 100 | Candidate probability. |
| `maxSites` | 0 | Maximum selected branches per function; 0 = unlimited. |
| `loops` | `skip` | `skip` excludes branches in LoopInfo loops; `include` permits them. |
| `scope` | `function` | `module` is unsupported. |

Example: `indbr(prob=70,maxSites=16,loops=skip)`.

### icall

Converts eligible direct `call` and `invoke` instructions into indirect calls
using two independent per-callsite layers:

1. **API Call Indirection:** an outer private scalar cell decodes the address
   of the inner cell.
2. **icall target encoding:** the inner private scalar cell decodes the actual
   function target.

Each layer has its own relative initializer, key and volatile load. Each
callsite owns two private `i64` cells; no shared pointer table, runtime
resolver, constructor or guard is emitted.

The pass changes only the called operand on the original `CallBase`, retaining
calling convention, attributes (`sret`, `byval`, `signext`, `zeroext`),
operand bundles, debug information and `invoke` normal/unwind edges.

The target must have local linkage or non-default ELF visibility. Imports,
default-visible/preemptible symbols, varargs, intrinsics, generated helpers,
already-indirect calls, inline assembly, `musttail` and `callbr` are skipped.
Only integral 64-bit address-space-0 function pointers are supported.
This does not hide external imports such as `dlclose` from the ELF dynamic
symbol table. Both relative relocations must be validated with the NDK r30
`lld`; the keys are not cryptographic protection.

| Key | Default | Meaning |
|---|---:|---|
| `prob` | 100 | Candidate probability. |
| `maxSites` | 0 | Maximum transformed callsites per function; each site creates two cells. |
| `loops` | `skip` | `skip` excludes calls in LoopInfo loops; `include` permits them. |
| `external` | `skip` | `include` does not override PIC/interposition restrictions. |
| `mode`, `cache`, `scope` | legacy | Accepted by shared config parsing but do not select a backend. |

Example: `icall(prob=70,maxSites=16,loops=skip)`.

### indgv

Rewrites eligible global-variable references through a private resolver
created per function. The resolver dispatches through a `switch` whose
32-bit case IDs are randomized and dispersed per function. It is not a
pointer table and does not share state with `indbr` or `icall`.

Direct instruction operands, nested `ConstantExpr` trees and constant
aggregates (arrays, structs and fixed vectors) are materialized when supported.
PHI values are resolved in the corresponding predecessor before its
terminator, so the value dominates the incoming edge.

TLS, non-zero address spaces, appending globals, special compiler sections,
`icall`-owned cells, EH/funclet uses, inline assembly, aliases, global
initializers and unsupported constant-expression opcodes remain direct.
The resolver is private, `noinline`, `optnone` and `nounwind`: `optnone`
protects the dispatch body from being folded into direct references, at the
cost of larger `.text` and fewer optimizations inside the resolver.

| Key | Default | Meaning |
|---|---:|---|
| `prob` | 100 | Candidate global probability. |
| `maxSites` | 0 | Maximum selected globals per function; 0 = unlimited. |
| `scope` | `function` | `module` is unsupported. |

Example: `indgv(prob=80,maxSites=24)`.

### Combined use

```c
__attribute__((annotate("obf: indbr, icall, indgv, strenc")))
uint32_t protected(uint32_t x, uint32_t y);
```
__attribute__((annotate("obf: indbr, icall, indgv, strenc")))
uint32_t protected(uint32_t x, uint32_t y);
```

Or, for a whole file, `-mllvm -obf-default="indbr,icall,indgv,strenc"`.

---

### split

Basic-block splitting — increases CFG complexity by splitting each block into multiple
sub-blocks connected with unconditional branches.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `num` / `n` | 5 | 2–10 | Split factor. Higher values create more blocks. |

Example:

```c
__attribute__((annotate("obf: split(num=6)")))
```

<p align="center">
  <img src="img/cfg_split.svg" alt="obf_target CFG after basic-block split — 18 to 54 blocks" width="300">
</p>

---

### sdiff

Semantic diffusion — volatile-slot masking that resists local value propagation and
constant folding by the optimizer.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 45 | 1–100 | Probability (%) to apply at a candidate site. |
| `slots` | 3 | 1–8 | Number of volatile slots used. |
| `maxSites` / `max` / `sites` | 80 | 1–2000 | Maximum transformed sites per function. |

Example:

```c
__attribute__((annotate("obf: sdiff(prob=35,slots=2,maxSites=60)")))
```

---

### bcf

Bogus control flow — inserts opaque predicates (always-true/always-false conditions) and
injects fake edges into the CFG to confuse decompilers and CFG analysis tools.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 30 | 0–100 | Site probability (%). |
| `loop` | 1 | 1–10 | Number of application rounds. |
| `maxBlocks` / `max` | 5000 | 0–100000 | Hard maximum block count (safety valve). |

Example:

```c
__attribute__((annotate("obf: bcf(prob=40,loop=1,maxBlocks=4000)")))
```

<p align="center">
  <img src="img/cfg_bcf.svg" alt="obf_target CFG after bogus control flow — 18 to 86 blocks, 135 opaque predicates" width="320">
</p>

---

### flattening

CFG flattening — replaces the original control flow graph with a dispatcher/state machine.
All original blocks become cases of a central switch; control flow is encoded as state
variable updates.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `minBlocks` | 3 | 2–100000 | Minimum original blocks required to flatten. |
| `maxBlocks` | 200 | 2–200000 | Maximum blocks considered (must be ≥ `minBlocks`). |
| `allowIndirect` / `indirect` | 0 | 0/1 | Allow indirect dispatch forms (higher risk, more confusion). |
| `hybrid` | 1 | 0/1 | Enable hybrid/structured flattening strategies. |
| `opaqueState` | 1 | 0/1 | Store state updates as opaque expressions instead of constants. |
| `fakeTransitions` / `fake` | 0 | 0/1 | Inject hard-false transitions + optional fake cases. |
| `fakeCases` | 0 | 0–64 | Extra fake cases per dispatcher (requires `fakeTransitions=1`). |
| `perDispatcherDomain` / `domain` | 1 | 0/1 | Per-dispatcher switch domain encoding. |
| `obfuscateStatePtr` / `ptr` | 1 | 0/1 | Pointer games around state storage. |
| `opaqueAliasStatePtr` / `alias` | 1 | 0/1 | Add hard-false alias pointers to confuse alias analysis. |

> [!WARNING]
> `flattening` **conflicts with `vm`** — both restructure the entire CFG.
> Use one or the other, not both, on the same function.

Example:

```c
__attribute__((annotate("obf: flattening(minBlocks=3,maxBlocks=160,fakeTransitions=1,fakeCases=2)")))
```

<p align="center">
  <img src="img/cfg_pair_flattening.svg" alt="obf_target CFG before and after flattening — structured control flow replaced by one dispatcher" width="560">
</p>

---

### shield

Anti-optimization shield — post-obfuscation hardening that inserts volatile barriers, opaque
identity operations, dead-store protection patterns, and CFG guards to resist the LLVM
optimizer from simplifying obfuscated code in a subsequent optimization pass.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `maxSites` | 200 | 0–10000 | Maximum insertion sites. |
| `volatileBarriers` / `volatile` | 1 | 0/1 | Insert volatile load/store barriers. |
| `opaqueIdentities` / `identity` | 1 | 0/1 | Insert opaque identity operations. |
| `deadStoreProtect` / `dse` | 1 | 0/1 | Add dead-store protection patterns. |
| `cfgGuards` / `cfg` | 1 | 0/1 | Add CFG guard patterns. |

Example:

```c
__attribute__((annotate("obf: shield(maxSites=250,volatile=1,identity=1,dse=1,cfg=1)")))
```

---

### adec

Anti-decompiler hardening — inserts patterns specifically designed to confuse decompilers and
disassemblers: `indirectbr` trampolines, inline-asm junk bytes, fake stack frame entries, opaque
predicate dead blocks, indirect calls via volatile slots, and pointer aliasing via
`ptrtoint` chains.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 50 | 1–100 | Site probability (%). |
| `maxSites` | 40 | 1–500 | Maximum insertion sites. |
| `strength` | 2 | 0–3 | Complexity level (0 = minimal, 3 = maximum). |
| `enableIndirectBr` / `indirectbr` | 1 | 0/1 | `indirectbr` trampolines. |
| `enableAsmAntiDisasm` / `asm` | 1 | 0/1 | Inline-asm junk bytes (target-dependent). |
| `enableStackPollution` / `stack` | 1 | 0/1 | Fake stack frame entries and noise. |
| `enableDeadCodeDecoys` / `decoy` | 1 | 0/1 | Opaque predicate + dead-code decoy blocks. |
| `enableCallObfuscation` / `call` | 1 | 0/1 | Indirect call via volatile slots. |
| `enableAliasConfusion` / `alias` | 1 | 0/1 | Pointer aliasing via `ptrtoint` chains. |

Example:

```c
__attribute__((annotate("obf: adec(prob=70,strength=2,maxSites=25,asm=0)")))
```

<p align="center">
  <img src="img/cfg_adec.svg" alt="obf_target CFG after anti-decompiler hardening — 18 to 48 blocks with indirectbr trampolines" width="300">
</p>

---

### vm

Code virtualisation — the strongest available transformation. Compiles the entire function body
into a **private bytecode stream** stored in a read-only global, then replaces the function body
with a minimal interpreter (fetch–decode–execute loop). No original basic blocks or instruction
patterns survive in the emitted IR.

See **[VM.md](VM.md)** for the full reference (ISA, bytecode layout, hardening layers, the
structural features below, interaction with other passes, debugging tips).

The easiest way in is a **preset** bundle; explicit knobs override it:

| `preset=` | Gives you |
|---|---|
| `light` | Structural virtualisation only. |
| `medium` | Today's defaults (bit-identical to a bare `vm`). |
| `high` | `medium` + structural hardening + threaded & IP-keyed dispatch. |
| `max` | The strongest tier — everything below, plus a private, metamorphic engine per function, `handlerVariants=4`, and `handlerDecoys=2` (28 static + live decoy handlers on the plain engine; the inner nested engine layer from `nestedVM=1` skips decoys). |

Common knobs (see VM.md for the full list):

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `preset` | — | light/medium/high/max | Canned knob bundle (above). |
| `minBlocks` | 1 | 1–∞ | Skip virtualisation if the function has fewer than N basic blocks. |
| `maxBlocks` | 400 | 0–∞ | Skip virtualisation if the function has more than N blocks (0 = no limit). |
| `obfRegIdx` | 1 | 0/1 | XOR every register-index byte in the bytecode with a compile-time salt. |
| `encBytecode` | 1 | 0/1 | AES-128-CTR-encrypt the bytecode; a `.init_array` ctor decrypts it at load time. |
| `lazyDecrypt` | 0 | 0/1 | Decrypt bytecode per-fetch so it stays ciphertext at rest (needs `encBytecode`). |
| `constInStream` | 0 | 0/1 | Hide constants inside the encrypted bytecode instead of plaintext stores. |
| `hardened` | 0 | 0/1 | MBA expressions + opaque predicates on handler blocks; enables anti-debug traps. |
| `regEncrypt` | 0 | 0/1 | XOR-encrypt virtual register values at rest in the register file. |
| `antiDebug` | 1 | 0/1 | Anti-debug timing traps in the interpreter (effective only when `hardened=1`). |
| `bindAntiDebug` | 0 | 0/1 | Fold debugger detection into the AES key — wrong key → garbage under a debugger. |
| `nestedVM` | 0 | 0/1 | Virtualise hot arithmetic handlers against a second interpreter (depth-2). |
| `threadedDispatch` | 0 | 0/1 | Inline dispatch into every handler — no single central dispatch loop. |
| `keyedDispatch` | 0 | 0/1 | Key each opcode byte by instruction pointer; defeats static byte→handler maps. |
| `superOps` | 0 | 0/1 | Fuse `mul`+`add`, `shl`+`add`, `icmp`+`select`, and `and`+`icmp==0/!=0` chains into single super-operator opcodes. |
| `randISA` | 0 | 0/1 | Per-build permutation of operand-field encodings; no cross-build signature. |
| `enginePoolSize` | 1 | 1–∞ | Spread functions across N structurally-distinct engines. |
| `perFnEngine` | 0 | 0/1 | Give this function its own dedicated engine. |
| `metamorphicEngines` | 0 | 0/1 | Diversify each engine's handler bodies (needs a pool or `perFnEngine`). |
| `adDispatchThreshold` | 5000 | — | RDTSC delta (cycles) for the dispatch-level timing gate. |
| `adHandlerThreshold` | 5000 | — | RDTSC delta (cycles) for handler-level spot checks. |

> The old `useAES` knob was removed — AES-128-CTR is now the only bytecode cipher.

> [!WARNING]
> `vm` **conflicts with `flattening`** — both completely restructure the CFG.
> Combining them on the same function is not supported and will be rejected by the pipeline.

> [!NOTE]
> `vm` does not support functions containing EH pads, `invoke`, `callbr`, `indirectbr`, or
> `naked` attributes. The pass will silently skip ineligible functions and record a skip reason
> in the obfuscation report.

Examples:

```c
// Minimal — virtualise with default layers (AES + register-index XOR)
__attribute__((annotate("obf: vm")))
int minimal(int x) { return x + 1; }

// Standard — explicit defaults
__attribute__((annotate("obf: vm(obfRegIdx=1,encBytecode=1)")))
int standard(int x, int y) { return x * y; }

// Strongest single tier — full stack + a private, metamorphic engine per function
__attribute__((annotate("obf: vm(preset=max)")))
int protected_fn(int key, int data) { return key ^ data; }

// Hand-picked hardening: register encryption + anti-debug + tighter dispatch gate
__attribute__((annotate("obf: vm(hardened=1,regEncrypt=1,antiDebug=1,adDispatchThreshold=3000)")))
int licensed(int key, int data) { return key ^ data; }
```

---

### strenc

String encryption — **module-only** pass. Finds string literal globals whose length meets the
minimum threshold and encrypts them at compile time. In the common case each using function
decrypts the string into a per-call stack buffer. Strings that need a stable address
(referenced from static aggregates, or whose pointer escapes the function: returned, stored
into a global, or retained by a callee) are instead decrypted in place by a priority-0 module
constructor that runs before C++ dynamic initialisation.

Three ciphers are available via the `cipher` key:

- **`chacha`** *(default)* — ChaCha20 (tableless: 256-bit key + 96-bit nonce, no AES S-box
  tables in the binary, and the key is stored masked). Takes precedence over `aes` when both
  are requested.
- **`aes`** — AES-128-CTR. Uses the shared `__obf_aes_ctr_decrypt` runtime (the same stub the
  `vm` pass links when it encrypts bytecode).
- **`xor`** — legacy XOR keystream. Weakest; kept as a lightweight fallback.

By default, actual printf conversion directives (such as `%s`, `%02x`, and positional `%1$s`) are preserved so format strings remain valid at their call sites. A percent sign in ordinary text, such as `100% complete`, is not enough to classify a string as a format string and the text remains eligible for encryption. Use `encfmt=1` to opt into encrypting format directives too.

Enabled when at least one annotated function includes `strenc(...)` anywhere in the module. Cipher selection and the format-string policy are resolved **module-wide**: if any annotated function opts into a cipher or `encfmt=1`, that setting applies to every eligible string in the module.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `minlen` / `minLength` / `min` | 4 | 1–100 | Minimum string length to encrypt. |
| `cipher` | `chacha` | `aes`/`chacha`/`xor` | Cipher selection (see above). `chacha` is the default and wins over `aes`. |
| `aes` | 1 | 0/1 | Shorthand toggle for the AES path. Explicit `aes=1` selects AES over the `chacha` default; `cipher=` still overrides. |
| `keysplit` | 1 | 0/1 | AES path only — split the 176-byte AES round-key schedule across module segments so the full key never appears contiguously. |
| `skipfmt` / `skipformat` | 1 | 0/1 | Preserve recognized printf format directives; ordinary percent text is still encrypted. |
| `encfmt` / `encryptformat` | 0 | 0/1 | Encrypt printf format strings too. Module-wide when enabled. |

Example:

```c
// Default ChaCha20, tableless (no AES tables in the binary)
__attribute__((annotate("obf: strenc(minlen=6)")))
void init(void) { puts("confidential string"); }

// Opt into AES-128-CTR
__attribute__((annotate("obf: strenc(minlen=4,cipher=aes)")))
void init2(void) { puts("another secret"); }
```

---

### watermark

Plant a plaintext, decompiler-visible string **inside** the annotated function.
Hex-Rays / Ghidra typically recover `v1 = "Protected by Yan";` at the top of
the function, and the string shows up in xrefs. The pass runs last in the
function pipeline so `flattening`, `vm`, `indgv` and `adec` cannot hide the
direct reference. `strenc` never encrypts the watermark global and `indgv`
never indirects it.

| Key | Default | Meaning |
|---|---|---|
| `text` / `msg` / `value` | `-obf-watermark` | Per-function plaintext. Quoted values may contain spaces. |

If neither the annotation nor `-obf-watermark` supplies text, the pass warns
and skips that function. Unannotated functions are left unchanged unless
`-obf-default` includes `watermark`.

```c
__attribute__((annotate("obf: watermark(text=\"Protected by Yan\")")))
int licensed(int key) { return key ^ 0x51; }

__attribute__((annotate("obf: watermark, mba, flattening, strenc, indgv")))
int licensed_combo(int key) { return key + 3; }
```

```bash
# Inherit the module default text
-mllvm -obf-watermark="ARCHAIC | MeuProduto"
# annotation: obf: watermark

# Apply to every eligible function
-mllvm -obf-default='watermark' -mllvm -obf-watermark="ARCHAIC | MeuProduto"
```

The module-level `-obf-watermark` constructor path is unchanged and can be
used together with per-function anchors.

---

## Choosing an obfuscation strategy

Start small and scale up: verify correctness at each step before adding more passes.

### Pipeline execution order

The driver enforces the following partial order (earlier = runs first):

<p align="center">
  <img src="img/pipeline_order.svg" alt="Pipeline execution order with the flattening/vm conflict" width="820">
</p>

`vm` runs after all other function passes if combined with them. Because `vm` virtualises the
entire function, pre-passes that transform the IR before it (mba, bcf, etc.) make the resulting
bytecode harder to reverse since the virtual ISA now encodes pre-obfuscated logic.

### Recommended bundles

**Light — low risk, fast compile/run:**

```c
__attribute__((annotate("obf: mba(prob=40,maxSites=60), substitution(loop=1), sdiff(prob=25,maxSites=40), split(num=4)")))
```

**Medium — balanced:**

```c
__attribute__((annotate("obf: mba(prob=70,maxSites=120,maxDepth=3), substitution(loop=2), vcall(prob=25,indexStrength=2), split(num=6), bcf(prob=25,loop=1,maxBlocks=4000)")))
```

**Heavy — structural:**

```c
// Medium + CFG flattening + post-hardening
__attribute__((annotate("obf: mba(prob=70), substitution(loop=2), split(num=6), bcf(prob=25), flattening(minBlocks=3,maxBlocks=160,fakeTransitions=1,fakeCases=2), shield(maxSites=300), adec(prob=60,strength=2,maxSites=50)")))
```

**Maximum — full virtualisation:**

```c
// Pre-obfuscate then virtualise the result
__attribute__((annotate("obf: mba(prob=70), bcf(prob=30), vm(hardened=1,regEncrypt=1)")))
```

### Trade-offs and pitfalls

- **CFG transforms explode IR size**: `bcf` + `flattening` is powerful but can significantly
  impact compile time and binary size. Use the IR budget knobs to cap growth.
- **`vm` is the heaviest option**: it replaces the entire function. Runtime overhead is real —
  use it only for the most sensitive functions. See [VM.md](VM.md) for performance guidance.
- **Budgets matter**: if the report shows many "skipped due to budget" entries, lower
  probabilities or raise global budget knobs (`-obf-ir-budget-multiplier`, `-obf-ir-budget-max`).
- **Start deterministic**: fix `-obf-seed` during development so issues are reproducible.
- **Don't combine `vm` and `flattening`** on the same function — they conflict.

---

## Troubleshooting

**Invalid IR / miscompile:**
- Use `-obf-verify` to catch invalid IR as close to the introducing transform as possible.
- Use `-obf-report-dir` to identify which pass changed the CFG and how.
- Bisect: start with a single pass, confirm it works, add passes one at a time.

**Wrong config being applied:**
- Use `-passes=obf-dump-config` to print the resolved per-function config.
- Confirm annotation syntax — check parenthesis balance and key names.

**Function unexpectedly skipped:**
- Check `-obf-verbose` output for skip reasons.
- Common caps: `-obf-max-function-insts`, `-obf-max-function-blocks`, `-obf-max-loop-depth`.
- For `vm`: check eligibility (no EH, no `invoke`, no `callbr`, block count within range).
- Check IR budget utilization in the report JSON.

**Bloated binary / slow compile:**
- Lower probabilities (`prob=20` instead of `prob=70`).
- Reduce `maxDepth`, `loop`, `maxSites`.
- Limit which functions are annotated.
- Raise budget limit or reduce multiplier to allow earlier budget-based skips.

**O2 optimization undoes obfuscation:**
- Use `shield` to harden volatile barriers and opaque identities against the optimizer.
- Confirm inserted volatile loads/stores are truly optimization-resistant.
- Use `--o2-gate` in the test suite to verify survival.
- For the strongest resistance, use `vm` — the interpreter loop is opaque to the optimizer.
### indgv

Rewrites eligible global-variable references through a private resolver
created per function. The resolver dispatches through a `switch` whose
32-bit case IDs are randomized and dispersed per function. It is not a
pointer table and does not share state with `indbr` or `icall`.

Direct instruction operands, nested `ConstantExpr` trees and constant
aggregates (arrays, structs and fixed vectors) are materialized when supported.
PHI values are resolved in the corresponding predecessor before its
terminator, so the value dominates the incoming edge.

TLS, non-zero address spaces, appending globals, special compiler sections,
`icall`-owned cells, EH/funclet uses, inline assembly, aliases, global
initializers and unsupported constant-expression opcodes remain direct.
The resolver is private, `noinline`, `optnone` and `nounwind`: `optnone`
protects the dispatch body from being folded into direct references, at the
cost of larger `.text` and fewer optimizations inside the resolver.

| Key | Default | Meaning |
|---|---:|---|
| `prob` | 100 | Candidate global probability. |
| `maxSites` | 0 | Maximum selected globals per function; 0 = unlimited. |
| `scope` | `function` | `module` is unsupported. |

Example: `indgv(prob=80,maxSites=24)`.

### Combined use

```c
__attribute__((annotate("obf: indbr, icall, indgv, strenc")))
uint32_t protected(uint32_t x, uint32_t y);
```
__attribute__((annotate("obf: indbr, icall, indgv, strenc")))
uint32_t protected(uint32_t x, uint32_t y);
```

Or, for a whole file, `-mllvm -obf-default="indbr,icall,indgv,strenc"`.

---

### split

Basic-block splitting — increases CFG complexity by splitting each block into multiple
sub-blocks connected with unconditional branches.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `num` / `n` | 5 | 2–10 | Split factor. Higher values create more blocks. |

Example:

```c
__attribute__((annotate("obf: split(num=6)")))
```

<p align="center">
  <img src="img/cfg_split.svg" alt="obf_target CFG after basic-block split — 18 to 54 blocks" width="300">
</p>

---

### sdiff

Semantic diffusion — volatile-slot masking that resists local value propagation and
constant folding by the optimizer.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 45 | 1–100 | Probability (%) to apply at a candidate site. |
| `slots` | 3 | 1–8 | Number of volatile slots used. |
| `maxSites` / `max` / `sites` | 80 | 1–2000 | Maximum transformed sites per function. |

Example:

```c
__attribute__((annotate("obf: sdiff(prob=35,slots=2,maxSites=60)")))
```

---

### bcf

Bogus control flow — inserts opaque predicates (always-true/always-false conditions) and
injects fake edges into the CFG to confuse decompilers and CFG analysis tools.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 30 | 0–100 | Site probability (%). |
| `loop` | 1 | 1–10 | Number of application rounds. |
| `maxBlocks` / `max` | 5000 | 0–100000 | Hard maximum block count (safety valve). |

Example:

```c
__attribute__((annotate("obf: bcf(prob=40,loop=1,maxBlocks=4000)")))
```

<p align="center">
  <img src="img/cfg_bcf.svg" alt="obf_target CFG after bogus control flow — 18 to 86 blocks, 135 opaque predicates" width="320">
</p>

---

### flattening

CFG flattening — replaces the original control flow graph with a dispatcher/state machine.
All original blocks become cases of a central switch; control flow is encoded as state
variable updates.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `minBlocks` | 3 | 2–100000 | Minimum original blocks required to flatten. |
| `maxBlocks` | 200 | 2–200000 | Maximum blocks considered (must be ≥ `minBlocks`). |
| `allowIndirect` / `indirect` | 0 | 0/1 | Allow indirect dispatch forms (higher risk, more confusion). |
| `hybrid` | 1 | 0/1 | Enable hybrid/structured flattening strategies. |
| `opaqueState` | 1 | 0/1 | Store state updates as opaque expressions instead of constants. |
| `fakeTransitions` / `fake` | 0 | 0/1 | Inject hard-false transitions + optional fake cases. |
| `fakeCases` | 0 | 0–64 | Extra fake cases per dispatcher (requires `fakeTransitions=1`). |
| `perDispatcherDomain` / `domain` | 1 | 0/1 | Per-dispatcher switch domain encoding. |
| `obfuscateStatePtr` / `ptr` | 1 | 0/1 | Pointer games around state storage. |
| `opaqueAliasStatePtr` / `alias` | 1 | 0/1 | Add hard-false alias pointers to confuse alias analysis. |

> [!WARNING]
> `flattening` **conflicts with `vm`** — both restructure the entire CFG.
> Use one or the other, not both, on the same function.

Example:

```c
__attribute__((annotate("obf: flattening(minBlocks=3,maxBlocks=160,fakeTransitions=1,fakeCases=2)")))
```

<p align="center">
  <img src="img/cfg_pair_flattening.svg" alt="obf_target CFG before and after flattening — structured control flow replaced by one dispatcher" width="560">
</p>

---

### shield

Anti-optimization shield — post-obfuscation hardening that inserts volatile barriers, opaque
identity operations, dead-store protection patterns, and CFG guards to resist the LLVM
optimizer from simplifying obfuscated code in a subsequent optimization pass.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `maxSites` | 200 | 0–10000 | Maximum insertion sites. |
| `volatileBarriers` / `volatile` | 1 | 0/1 | Insert volatile load/store barriers. |
| `opaqueIdentities` / `identity` | 1 | 0/1 | Insert opaque identity operations. |
| `deadStoreProtect` / `dse` | 1 | 0/1 | Add dead-store protection patterns. |
| `cfgGuards` / `cfg` | 1 | 0/1 | Add CFG guard patterns. |

Example:

```c
__attribute__((annotate("obf: shield(maxSites=250,volatile=1,identity=1,dse=1,cfg=1)")))
```

---

### adec

Anti-decompiler hardening — inserts patterns specifically designed to confuse decompilers and
disassemblers: `indirectbr` trampolines, inline-asm junk bytes, fake stack frame entries, opaque
predicate dead blocks, indirect calls via volatile slots, and pointer aliasing via
`ptrtoint` chains.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `prob` | 50 | 1–100 | Site probability (%). |
| `maxSites` | 40 | 1–500 | Maximum insertion sites. |
| `strength` | 2 | 0–3 | Complexity level (0 = minimal, 3 = maximum). |
| `enableIndirectBr` / `indirectbr` | 1 | 0/1 | `indirectbr` trampolines. |
| `enableAsmAntiDisasm` / `asm` | 1 | 0/1 | Inline-asm junk bytes (target-dependent). |
| `enableStackPollution` / `stack` | 1 | 0/1 | Fake stack frame entries and noise. |
| `enableDeadCodeDecoys` / `decoy` | 1 | 0/1 | Opaque predicate + dead-code decoy blocks. |
| `enableCallObfuscation` / `call` | 1 | 0/1 | Indirect call via volatile slots. |
| `enableAliasConfusion` / `alias` | 1 | 0/1 | Pointer aliasing via `ptrtoint` chains. |

Example:

```c
__attribute__((annotate("obf: adec(prob=70,strength=2,maxSites=25,asm=0)")))
```

<p align="center">
  <img src="img/cfg_adec.svg" alt="obf_target CFG after anti-decompiler hardening — 18 to 48 blocks with indirectbr trampolines" width="300">
</p>

---

### vm

Code virtualisation — the strongest available transformation. Compiles the entire function body
into a **private bytecode stream** stored in a read-only global, then replaces the function body
with a minimal interpreter (fetch–decode–execute loop). No original basic blocks or instruction
patterns survive in the emitted IR.

See **[VM.md](VM.md)** for the full reference (ISA, bytecode layout, hardening layers, the
structural features below, interaction with other passes, debugging tips).

The easiest way in is a **preset** bundle; explicit knobs override it:

| `preset=` | Gives you |
|---|---|
| `light` | Structural virtualisation only. |
| `medium` | Today's defaults (bit-identical to a bare `vm`). |
| `high` | `medium` + structural hardening + threaded & IP-keyed dispatch. |
| `max` | The strongest tier — everything below, plus a private, metamorphic engine per function, `handlerVariants=4`, and `handlerDecoys=2` (28 static + live decoy handlers on the plain engine; the inner nested engine layer from `nestedVM=1` skips decoys). |

Common knobs (see VM.md for the full list):

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `preset` | — | light/medium/high/max | Canned knob bundle (above). |
| `minBlocks` | 1 | 1–∞ | Skip virtualisation if the function has fewer than N basic blocks. |
| `maxBlocks` | 400 | 0–∞ | Skip virtualisation if the function has more than N blocks (0 = no limit). |
| `obfRegIdx` | 1 | 0/1 | XOR every register-index byte in the bytecode with a compile-time salt. |
| `encBytecode` | 1 | 0/1 | AES-128-CTR-encrypt the bytecode; a `.init_array` ctor decrypts it at load time. |
| `lazyDecrypt` | 0 | 0/1 | Decrypt bytecode per-fetch so it stays ciphertext at rest (needs `encBytecode`). |
| `constInStream` | 0 | 0/1 | Hide constants inside the encrypted bytecode instead of plaintext stores. |
| `hardened` | 0 | 0/1 | MBA expressions + opaque predicates on handler blocks; enables anti-debug traps. |
| `regEncrypt` | 0 | 0/1 | XOR-encrypt virtual register values at rest in the register file. |
| `antiDebug` | 1 | 0/1 | Anti-debug timing traps in the interpreter (effective only when `hardened=1`). |
| `bindAntiDebug` | 0 | 0/1 | Fold debugger detection into the AES key — wrong key → garbage under a debugger. |
| `nestedVM` | 0 | 0/1 | Virtualise hot arithmetic handlers against a second interpreter (depth-2). |
| `threadedDispatch` | 0 | 0/1 | Inline dispatch into every handler — no single central dispatch loop. |
| `keyedDispatch` | 0 | 0/1 | Key each opcode byte by instruction pointer; defeats static byte→handler maps. |
| `superOps` | 0 | 0/1 | Fuse `mul`+`add`, `shl`+`add`, `icmp`+`select`, and `and`+`icmp==0/!=0` chains into single super-operator opcodes. |
| `randISA` | 0 | 0/1 | Per-build permutation of operand-field encodings; no cross-build signature. |
| `enginePoolSize` | 1 | 1–∞ | Spread functions across N structurally-distinct engines. |
| `perFnEngine` | 0 | 0/1 | Give this function its own dedicated engine. |
| `metamorphicEngines` | 0 | 0/1 | Diversify each engine's handler bodies (needs a pool or `perFnEngine`). |
| `adDispatchThreshold` | 5000 | — | RDTSC delta (cycles) for the dispatch-level timing gate. |
| `adHandlerThreshold` | 5000 | — | RDTSC delta (cycles) for handler-level spot checks. |

> The old `useAES` knob was removed — AES-128-CTR is now the only bytecode cipher.

> [!WARNING]
> `vm` **conflicts with `flattening`** — both completely restructure the CFG.
> Combining them on the same function is not supported and will be rejected by the pipeline.

> [!NOTE]
> `vm` does not support functions containing EH pads, `invoke`, `callbr`, `indirectbr`, or
> `naked` attributes. The pass will silently skip ineligible functions and record a skip reason
> in the obfuscation report.

Examples:

```c
// Minimal — virtualise with default layers (AES + register-index XOR)
__attribute__((annotate("obf: vm")))
int minimal(int x) { return x + 1; }

// Standard — explicit defaults
__attribute__((annotate("obf: vm(obfRegIdx=1,encBytecode=1)")))
int standard(int x, int y) { return x * y; }

// Strongest single tier — full stack + a private, metamorphic engine per function
__attribute__((annotate("obf: vm(preset=max)")))
int protected_fn(int key, int data) { return key ^ data; }

// Hand-picked hardening: register encryption + anti-debug + tighter dispatch gate
__attribute__((annotate("obf: vm(hardened=1,regEncrypt=1,antiDebug=1,adDispatchThreshold=3000)")))
int licensed(int key, int data) { return key ^ data; }
```

---

### strenc

String encryption — **module-only** pass. Finds string literal globals whose length meets the
minimum threshold and encrypts them at compile time. In the common case each using function
decrypts the string into a per-call stack buffer. Strings that need a stable address
(referenced from static aggregates, or whose pointer escapes the function: returned, stored
into a global, or retained by a callee) are instead decrypted in place by a priority-0 module
constructor that runs before C++ dynamic initialisation.

Three ciphers are available via the `cipher` key:

- **`chacha`** *(default)* — ChaCha20 (tableless: 256-bit key + 96-bit nonce, no AES S-box
  tables in the binary, and the key is stored masked). Takes precedence over `aes` when both
  are requested.
- **`aes`** — AES-128-CTR. Uses the shared `__obf_aes_ctr_decrypt` runtime (the same stub the
  `vm` pass links when it encrypts bytecode).
- **`xor`** — legacy XOR keystream. Weakest; kept as a lightweight fallback.

By default, actual printf conversion directives (such as `%s`, `%02x`, and positional `%1$s`) are preserved so format strings remain valid at their call sites. A percent sign in ordinary text, such as `100% complete`, is not enough to classify a string as a format string and the text remains eligible for encryption. Use `encfmt=1` to opt into encrypting format directives too.

Enabled when at least one annotated function includes `strenc(...)` anywhere in the module. Cipher selection and the format-string policy are resolved **module-wide**: if any annotated function opts into a cipher or `encfmt=1`, that setting applies to every eligible string in the module.

| Key | Default | Range | Meaning |
|---|---:|---:|---|
| `minlen` / `minLength` / `min` | 4 | 1–100 | Minimum string length to encrypt. |
| `cipher` | `chacha` | `aes`/`chacha`/`xor` | Cipher selection (see above). `chacha` is the default and wins over `aes`. |
| `aes` | 1 | 0/1 | Shorthand toggle for the AES path. Explicit `aes=1` selects AES over the `chacha` default; `cipher=` still overrides. |
| `keysplit` | 1 | 0/1 | AES path only — split the 176-byte AES round-key schedule across module segments so the full key never appears contiguously. |
| `skipfmt` / `skipformat` | 1 | 0/1 | Preserve recognized printf format directives; ordinary percent text is still encrypted. |
| `encfmt` / `encryptformat` | 0 | 0/1 | Encrypt printf format strings too. Module-wide when enabled. |

Example:

```c
// Default ChaCha20, tableless (no AES tables in the binary)
__attribute__((annotate("obf: strenc(minlen=6)")))
void init(void) { puts("confidential string"); }

// Opt into AES-128-CTR
__attribute__((annotate("obf: strenc(minlen=4,cipher=aes)")))
void init2(void) { puts("another secret"); }
```

---

### watermark

Plant a plaintext, decompiler-visible string **inside** the annotated function.
Hex-Rays / Ghidra typically recover `v1 = "Protected by Yan";` at the top of
the function, and the string shows up in xrefs. The pass runs last in the
function pipeline so `flattening`, `vm`, `indgv` and `adec` cannot hide the
direct reference. `strenc` never encrypts the watermark global and `indgv`
never indirects it.

| Key | Default | Meaning |
|---|---|---|
| `text` / `msg` / `value` | `-obf-watermark` | Per-function plaintext. Quoted values may contain spaces. |

If neither the annotation nor `-obf-watermark` supplies text, the pass warns
and skips that function. Unannotated functions are left unchanged unless
`-obf-default` includes `watermark`.

```c
__attribute__((annotate("obf: watermark(text=\"Protected by Yan\")")))
int licensed(int key) { return key ^ 0x51; }

__attribute__((annotate("obf: watermark, mba, flattening, strenc, indgv")))
int licensed_combo(int key) { return key + 3; }
```

```bash
# Inherit the module default text
-mllvm -obf-watermark="ARCHAIC | MeuProduto"
# annotation: obf: watermark

# Apply to every eligible function
-mllvm -obf-default='watermark' -mllvm -obf-watermark="ARCHAIC | MeuProduto"
```

The module-level `-obf-watermark` constructor path is unchanged and can be
used together with per-function anchors.

---

## Choosing an obfuscation strategy

Start small and scale up: verify correctness at each step before adding more passes.

### Pipeline execution order

The driver enforces the following partial order (earlier = runs first):

<p align="center">
  <img src="img/pipeline_order.svg" alt="Pipeline execution order with the flattening/vm conflict" width="820">
</p>

`vm` runs after all other function passes if combined with them. Because `vm` virtualises the
entire function, pre-passes that transform the IR before it (mba, bcf, etc.) make the resulting
bytecode harder to reverse since the virtual ISA now encodes pre-obfuscated logic.

### Recommended bundles

**Light — low risk, fast compile/run:**

```c
__attribute__((annotate("obf: mba(prob=40,maxSites=60), substitution(loop=1), sdiff(prob=25,maxSites=40), split(num=4)")))
```

**Medium — balanced:**

```c
__attribute__((annotate("obf: mba(prob=70,maxSites=120,maxDepth=3), substitution(loop=2), vcall(prob=25,indexStrength=2), split(num=6), bcf(prob=25,loop=1,maxBlocks=4000)")))
```

**Heavy — structural:**

```c
// Medium + CFG flattening + post-hardening
__attribute__((annotate("obf: mba(prob=70), substitution(loop=2), split(num=6), bcf(prob=25), flattening(minBlocks=3,maxBlocks=160,fakeTransitions=1,fakeCases=2), shield(maxSites=300), adec(prob=60,strength=2,maxSites=50)")))
```

**Maximum — full virtualisation:**

```c
// Pre-obfuscate then virtualise the result
__attribute__((annotate("obf: mba(prob=70), bcf(prob=30), vm(hardened=1,regEncrypt=1)")))
```

### Trade-offs and pitfalls

- **CFG transforms explode IR size**: `bcf` + `flattening` is powerful but can significantly
  impact compile time and binary size. Use the IR budget knobs to cap growth.
- **`vm` is the heaviest option**: it replaces the entire function. Runtime overhead is real —
  use it only for the most sensitive functions. See [VM.md](VM.md) for performance guidance.
- **Budgets matter**: if the report shows many "skipped due to budget" entries, lower
  probabilities or raise global budget knobs (`-obf-ir-budget-multiplier`, `-obf-ir-budget-max`).
- **Start deterministic**: fix `-obf-seed` during development so issues are reproducible.
- **Don't combine `vm` and `flattening`** on the same function — they conflict.

---

## Troubleshooting

**Invalid IR / miscompile:**
- Use `-obf-verify` to catch invalid IR as close to the introducing transform as possible.
- Use `-obf-report-dir` to identify which pass changed the CFG and how.
- Bisect: start with a single pass, confirm it works, add passes one at a time.

**Wrong config being applied:**
- Use `-passes=obf-dump-config` to print the resolved per-function config.
- Confirm annotation syntax — check parenthesis balance and key names.

**Function unexpectedly skipped:**
- Check `-obf-verbose` output for skip reasons.
- Common caps: `-obf-max-function-insts`, `-obf-max-function-blocks`, `-obf-max-loop-depth`.
- For `vm`: check eligibility (no EH, no `invoke`, no `callbr`, block count within range).
- Check IR budget utilization in the report JSON.

**Bloated binary / slow compile:**
- Lower probabilities (`prob=20` instead of `prob=70`).
- Reduce `maxDepth`, `loop`, `maxSites`.
- Limit which functions are annotated.
- Raise budget limit or reduce multiplier to allow earlier budget-based skips.

**O2 optimization undoes obfuscation:**
- Use `shield` to harden volatile barriers and opaque identities against the optimizer.
- Confirm inserted volatile loads/stores are truly optimization-resistant.
- Use `--o2-gate` in the test suite to verify survival.
- For the strongest resistance, use `vm` — the interpreter loop is opaque to the optimizer.
