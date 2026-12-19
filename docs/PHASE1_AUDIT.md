# Phase 1 — Core Stabilization Audit

**Repository:** YanRhell/xollvm-ndk  
**Base:** main  
**Audit branch:** feature/phase-1-core-stabilization  
**Scope:** Static review of the current repository snapshot. No build or runtime execution was performed during this review.

## Executive summary

The repository already contains a substantial test harness, LLVM IR verification helpers, and dedicated implementation files for the pointer table, indirect calls, indirect globals, and VM verifier. Phase 1 should extend and connect these existing facilities rather than introduce a parallel framework.

One high-priority issue was identified in the pointer-table initialization path. It is a source-level finding and should be reproduced with a concurrency test before being treated as a runtime-confirmed defect.

## Findings

### HIGH — EncryptedPtrTable initialization is repeated and not synchronized

**Files:** `EncryptedPtrTable.cpp`, `include/llvm/Transforms/Obfuscator/EncryptedPtrTable.h`

**Evidence:**
- `EncryptedPtrTable::arm(Function&)` inserts a call to `InitFn` at the entry of every transformed function invocation.
- `makeInitFunction` emits the table stores but no once-only state, atomic guard, or synchronization.
- The emitted stores are volatile, but volatile does not provide inter-thread synchronization or atomicity.
- The header describes `arm()` as idempotent, but the implementation re-executes the stores on every call.

**Impact:**
- Repeated initialization adds work to every invocation of an affected function.
- Concurrent calls can write the same table slots without synchronization. This needs a dedicated race/concurrency test and a target-level validation before final severity is assigned.

**Recommended remediation:**
- Design a one-time initialization protocol with explicit acquire/release synchronization and a well-defined state machine.
- Ensure module-scoped tables are fully populated before publishing the initialized state.
- Avoid adding a runtime dependency unless the project explicitly accepts it.
- Add tests for first initialization, repeated calls, concurrent first use, and module-scoped tables.
- Validate generated IR with the verifier and execute stress tests under ThreadSanitizer where supported.

**Status:** Open — not modified in this audit commit.

### MEDIUM — Existing verifier helpers are minimal and need pipeline coverage review

**Files:** `include/llvm/Transforms/Obfuscator/ObfVerify.h`, `ObfuscationPipeline.cpp`

The existing function and module verifier helpers call LLVM's `verifyFunction` and `verifyModule`, which is a useful foundation. Phase 1 should verify that checks are placed at the intended transformation boundaries and that all relevant pipeline paths are covered. This audit did not establish that every pass boundary is currently checked.

**Status:** Requires targeted pipeline inspection and tests.

### INFORMATIONAL — A broad runtime test harness already exists

**Files:** `docs/TESTS.md`, `utils/obf_runtime_tests.py`, `utils/runner/`, `utils/cases/`, `utils/gates/`

The repository documents a differential runtime harness with multiple categories, seeds, optional O2 gates, cross-target execution, and strict skip checking. Phase 1 should reuse this harness and add focused cases for the P0 components instead of duplicating test infrastructure.

**Status:** Existing infrastructure identified; execution not performed.

### INFORMATIONAL — Windows NDK workflow disables LLVM assertions and built-in LLVM tests

**File:** `.github/workflows/build-llvm21-win-ndk.yml`

The Windows NDK build configures `LLVM_ENABLE_ASSERTIONS=OFF`, `LLVM_INCLUDE_TESTS=OFF`, and `LLVM_BUILD_TESTS=OFF`. This is reasonable for a release toolchain build, but it does not provide a debug/assertion-enabled validation job. Phase 1 should add or document a separate validation configuration rather than changing release settings blindly.

**Status:** Recommendation; no workflow changes made.

## Validation not yet performed

- No LLVM 21.1.8 compilation.
- No Android NDK r30 build.
- No runtime or concurrency stress tests.
- No sanitizer runs.
- No benchmark baseline.
- No ABI matrix validation.

## Next actions

1. Add a focused concurrency regression test for EncryptedPtrTable.
2. Design and implement a synchronized one-time initialization protocol.
3. Add focused ABI/calling-convention tests for `icall` and `indgv`.
4. Add VM memory-operation and edge-case tests.
5. Review verifier placement and make the verification mode explicit.
6. Run the existing runtime suite and Windows/NDK workflows; record actual results.
7. Compare performance before and after each correction.

No item is considered fixed until a corresponding test passes on a real build.


## Implementation progress — EncryptedPtrTable

**Branch:** `feature/phase-1-core-stabilization`

The initial implementation now contains a per-table i8 initialization guard with these states:

- `0`: uninitialized
- `1`: one thread owns initialization
- `2`: initialization completed

The generated initializer uses an acquire load for the fast path, a strong compare-exchange (acquire-release on success, acquire on failure) to claim initialization, and a release store after all pointer slots are populated. Contending callers wait using acquire loads. Pointer slots remain volatile for the existing anti-folding intent; volatile is not relied upon for synchronization.

The runtime test harness was extended so the existing `icall` IR gate checks for the guard, atomic claim, acquire loads, and release publication. A separate module-scope `icall` case was added to exercise the shared-table path.

**Files changed:**
- `EncryptedPtrTable.cpp`
- `include/llvm/Transforms/Obfuscator/EncryptedPtrTable.h`
- `utils/gates/indirect.py`
- `utils/cases/indirect.py`

**Important limitations:**
- The changes have been committed to the feature branch, but have not yet been compiled against LLVM 21.1.8.
- The IR gate is a structural regression check; it does not prove runtime race-freedom.
- No ThreadSanitizer or concurrent runtime stress test has been executed.
- No performance benchmark has been run. Every call still enters the initializer and performs an acquire load; this is intentionally a small fast path, but must be measured.

**Status:** Implementation draft committed; build and runtime validation pending.


## indgv — regressão adicional adicionada

Foi criado o caso `rt_indgv_atomic_volatile`, com um modelo C dedicado a exercitar:

- variável global acessada por operações `volatile`;
- variável global atualizada por `__atomic_fetch_add`;
- variável `__thread` que deve permanecer direta;
- execução diferencial baseline/ofuscada pelo runner existente.

O gate `indgv_atomic_volatile` verifica no LLVM IR que:
- os acessos diretos a `g_volatile` e `g_atomic` foram substituídos dentro de `obf_target`;
- a operação `atomicrmw` continua presente;
- o qualificador `volatile` continua presente;
- `g_tls` permanece referenciada diretamente;
- a tabela indireta e o protocolo de inicialização atômica foram emitidos.

**Arquivos adicionados/alterados nesta etapa:**
- `utils/programs/indirect/globals_atomic_volatile.c.tmpl`
- `utils/cases/indirect.py`
- `utils/gates/indirect.py`
- `docs/INDIRECT.md`
- `docs/README.md`
- `README.md`

**Status:** teste registrado no harness; execução real ainda pendente. O gate é uma verificação estrutural do IR e não substitui execução diferencial, sanitizers ou validação em Android.

## Organização e idioma

O README principal já estava em português. Foi criado `docs/README.md` como índice central, com mapa das pastas e links para os guias. O guia `docs/INDIRECT.md` foi traduzido e atualizado para refletir o protocolo atômico.

Os demais guias em inglês ainda não foram traduzidos; a tradução deve ser feita por documento, preservando comandos, nomes de opções, exemplos de código e links.


## CI leve do harness

Foi adicionado `.github/workflows/validate-harness.yml`, que valida em runner Ubuntu/Python 3.12:

- sintaxe dos módulos Python em `utils/`;
- importação do catálogo completo de casos e gates por meio de `--list`;
- renderização do novo modelo `indirect.globals_atomic_volatile` e presença dos elementos de teste.

Esse workflow não substitui a compilação LLVM nem os testes diferenciais com o compilador construído. No momento do registro desta atualização, ainda não há execução do workflow associada ao commit; portanto, o CI permanece aguardando confirmação do GitHub Actions.


# Fundação dos perfis e seleção inteligente (Fase 3 — incremento inicial)

Foi iniciado um incremento de arquitetura para perfis de compilação e seleção automática de funções, mantendo esta branch.

## Implementado nesta etapa

- `profiles/compilation-profiles.json`: perfis `fast`, `balanced`, `hardened` e `vm-diverse`, com especificação de passes, orçamento de IR, limites de tamanho, pontuação mínima e quantidade máxima de funções.
- `utils/obf_profile.py`: lê JSONL do pass `obf-metrics`, calcula pontuação determinística com métricas de CFG/código e gera argumentos Clang para o perfil.
- `-obf-include`: novo allow-list por nome de ligação exato. Quando usado com `-obf-default`, somente funções selecionadas recebem o perfil global. Anotações explícitas e `noobf` mantêm a precedência documentada; `-obf-all` continua sendo uma política de substituição independente.
- Teste de regressão `obf_default_include_exact` e gate `obf_default_include`.
- Autoteste do seletor incluído em `.github/workflows/validate-harness.yml`.
- `docs/PERFIS.md` e links no README/índice de documentação.

## Reutilização de funcionalidades existentes

A auditoria confirmou que o código já contém:
- `constenc` para proteção de constantes;
- `substitution` para substituição de instruções;
- `vm` com variantes de handlers, ISA aleatória, pool e engines metamórficas.

Os perfis configuram essas implementações existentes em vez de criar duplicatas com nomes diferentes.

## Limite explícito: Function Partitioning

O pass `split` atual divide blocos básicos dentro da mesma função. Não é outlining e não cria funções auxiliares. O pass real de Function Partitioning ainda não foi implementado; fazê-lo requer extração segura de regiões, captura de valores, reconstrução de SSA/PHI, preservação de atributos e tratamento explícito de EH, varargs, musttail, recursão e endereços de função. Não será ativado por alias ou documentação enganosa.

## Validação pendente

- Compilar a extensão com LLVM 21.1.8 e verificar a nova opção `-obf-include`.
- Executar o caso `obf_default_include_exact` com o compilador real.
- Executar `utils/obf_profile.py --self-test` no GitHub Actions.
- Verificar que a linha de comando gerada não excede os limites práticos do ambiente de build.
- Medir custo/benefício dos perfis em workloads Android reais.
- Revisar os nomes e parâmetros de VM contra os parsers de configuração em build/testes LLVM 21.1.8.

Este incremento adiciona a infraestrutura e os perfis; não declara novos algoritmos de transformação concluídos nem considera a Fase 3 finalizada.


## Resultado de CI LLVM 21 — confirmação de compilação

O workflow `.github/workflows/validate-harness.yml` foi ampliado com um job que instala LLVM 21.1.8, compila o plugin e executa um smoke test do allow-list exato.

**Execução confirmada:**
- GitHub Actions run: [#21](https://github.com/YanRhell/xollvm-ndk/actions/runs/50505843614)
- Commit testado: `ec4e64e4cabfeadd0f5ba64221c71e475759654e`
- Instalação LLVM 21.1.8: sucesso
- Compilação do alvo `Obfuscator`: sucesso
- Smoke test: sucesso — `selected_fn` recebeu `indbr`, `unselected_fn` permaneceu sem transformação via `-obf-default` + `-obf-include`
- Job de sintaxe Python, catálogo de testes, autoteste do seletor e fixture do `indgv`: sucesso

**Escopo da confirmação:** isso valida a compilação do plugin LLVM 21.1.8 e o comportamento do filtro de nomes exatos. Não equivale a executar toda a suíte runtime/differential, validar todos os passes dos quatro perfis ou testar o NDK/ABIs Android.
