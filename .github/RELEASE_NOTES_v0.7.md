# xOLLVM Build 0.7 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains, plugins e o pacote completo do Android NDK r30 para Windows, compilados a partir da branch `Archaic` no commit apontado pela tag `v0.7.0`. É uma atualização sobre a Build 0.6.1, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

Diferente das releases anteriores, a 0.7 não traz passes novos: é o resultado de uma auditoria de segurança e correção de 5 rodadas sobre toda a base de código existente, mais um conjunto de melhorias de engenharia (CI real, fuzzing, testes de regressão, supply-chain).

## Auditoria de segurança e correção (5 rodadas)

Cobertura: 100% dos passes de ofuscação do projeto foram lidos linha a linha por pelo menos uma rodada, com foco em correção, segurança de memória, determinismo e robustez do parsing de flags contra entrada malformada.

- **Bugs de crash/miscompilação**, incluindo uma falha criptográfica crítica e um bug crítico de hoisting de alloca, corrigidos nas duas primeiras rodadas.
- **Parsing de flags endurecido** em todos os passes, incluindo casos que permitiam burlar validação com valores negativos ou entrada com lixo à frente, e correção de bugs de ordenação do pipeline.
- **Handler de CALL da VM** recebeu correção de um índice sem limite (o bug mais severo encontrado na auditoria).
- Mais de uma dezena de bugs adicionais de crash, correção e não-determinismo, cobrindo passes como flattening, split, function-partitioning, bogusfuncs, string/constant encryption, rodatasplit, stackobf, function-merging e anti-decompiler.

Detalhes bug-a-bug ficam nos commits da auditoria e em `docs/SECURITY_AUDIT_ARCHAIC.md` / `docs/SECURITY_AUDIT_ARCHAIC_ROUND1.md` / `docs/FLAG_GRADES.md`, na branch `Archaic`.

## Engenharia e supply-chain

- **CI real**: a suíte completa de 292 testes de regressão runtime (`utils/obf_runtime_tests.py`) passou a rodar em todo push/PR, em vez de depender só de revisão manual.
- **Fuzzing do verificador de bytecode da VM** (`VMPass_Verifier`), via libFuzzer, integrado à CI.
- **Teste de regressão algébrico exaustivo** para as identidades de MBA e substituição, validando que as reescritas preservam semântica.
- **Parser numérico único e endurecido** (`NumericParse.h`) substituindo ~22 implementações duplicadas de parsing de inteiro espalhadas por `ObfuscationConfig.cpp`, fechando também gaps de validação que não tinham sido cobertos pela auditoria original.
- **Supply-chain**: as GitHub Actions de terceiros restantes passaram a ser fixadas por SHA; o release legado (`90-release-legacy-v2.yml`) deixou de confiar apenas no checksum hospedado no Google Drive, agora exigindo um SHA-256 esperado informado por quem dispara o release.

## Pacote completo do Android NDK r30 para Windows

O asset `xollvm-android-ndk-r30-windows-x86_64-v0.7.0.7z` é o Android NDK r30 oficial para Windows (`Pkg.Revision = 30.0.16248370`) com o toolchain xOLLVM LLVM 21.1.8 sobreposto em `toolchains/llvm/prebuilt/windows-x86_64/`.

O pacote pode ser apontado diretamente no Android Studio, no mesmo formato das releases anteriores. Os plugins `Obfuscator.so` e `Obfuscator.dylib` continuam disponíveis para `opt -load-pass-plugin=` / `clang -fpass-plugin=`.

## Origem

- Branch: `Archaic`.
- Tag: `v0.7.0`.
- Workflow: `Build • v0.7 • LLVM 21 / NDK r30`.
- NDK oficial usado no empacotamento: `https://dl.google.com/android/repository/android-ndk-r30-windows.zip`.
