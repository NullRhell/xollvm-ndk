# xOLLVM Build 0.6.1 — LLVM 21.1.8 / Android NDK r30

Esta release corrige o crash de `clang++` Release da Build 0.6.0 e publica de novo os toolchains, plugins e o pacote completo do Android NDK r30 para Windows, compilados a partir da branch `Archaic` no commit apontado pela tag `v0.6.1`. LLVM 21.1.8 e Android NDK r30 permanecem as referências.

## Correção principal: `discard-value-names` no Clang Release

Builds Release do Clang, inclusive o `clang++.exe` do Android NDK para Windows, ligam `LLVMContext::shouldDiscardValueNames()` por padrão. Nomes de `Instruction`, `BasicBlock`, `AllocaInst` e `Argument` viram `""`. Só `GlobalValue` (`Function`, `GlobalVariable`) conserva o nome.

Na 0.6.0, `hideConstantInt` em `Utils.cpp` reencontrava os slots de pin pelo `AllocaInst::getName()`. Com nomes descartados a busca falhava, o ponteiro ficava nulo e o passe emitia:

- `store volatile i64 %X, <null operand!>, align 8`
- `%Y = load volatile, align 8`

`ObfVerifyModulePass` rejeitava o módulo e `ObfuscationFunctionDriverPass` podia cair com `0xC0000005` ao inspecionar os loads/stores quebrados, em especial nos helpers `.obf.out.*`.

A identidade desses artefatos agora usa metadados `!obf.tag` / `!obf.bb` e o ponteiro devolvido na criação. Nenhum lookup de `AllocaInst`, `Instruction` ou `BasicBlock` depende de `getName()`.

## Auditoria do repositório

Além de `Utils.cpp`, a mesma regra foi aplicada aos lookups e filtros que liam nomes locais:

- slots de entropia, salt e pin em `Utils.cpp`, `OpaqueUtils.cpp`, `Substitution.cpp`, `IndirectBranch.cpp` e `IndirectCall.cpp`
- trampolim `fla.exit.trampoline` em `Flattening.cpp`
- filtros de `varsplit`, `stackobf`, `substitution(loop=N)` e watermark por função
- handlers da VM (`VariantOf` / `CallSubBlocks` em vez de prefixos `vm.*`)
- `AntiOptimizationShield` e o relatório de dificuldade, que passam a aceitar `!obf.tag`

`GlobalValue::getName()` continua válido.

## Combinação `strenc` + `structaccess` + `outline`

A pipeline completa da 0.6 também podia corromper o zeroize ChaCha depois de `outline`: o CodeExtractor partia os shares de `hideConstantInt`, e uma segunda passagem de `structaccess` reutilizava o mesmo `!obf.tag` e sobrescrevia o par. Cada `hideConstantInt` agora cria slots novos, e `outline`/`foutline` recusam blocos que ainda usam allocas marcadas.

## Teste de regressão

`utils/test_discard_value_names.py` cobre o `-obf-default` completo da 0.6, uma função `vm(...)`, classes virtuais, globais e acesso a campos, com `-discard-value-names` em `opt` e no `clang++` Release, em `-O0`/`-O2` no x86_64 e em `--target=aarch64-none-linux-android24 -fPIC`.

## Pacote completo do Android NDK r30 para Windows

O asset `xollvm-android-ndk-r30-windows-x86_64-v0.6.1.7z` é o Android NDK r30 oficial para Windows (`Pkg.Revision = 30.0.16248370`) com o toolchain xOLLVM LLVM 21.1.8 sobreposto em `toolchains/llvm/prebuilt/windows-x86_64/`.

O pacote pode ser apontado diretamente no Android Studio, no mesmo formato da 0.6.0. Os plugins `Obfuscator.so` e `Obfuscator.dylib` continuam disponíveis para `opt -load-pass-plugin=` / `clang -fpass-plugin=`.

## Origem

- Branch: `Archaic`.
- Tag: `v0.6.1`.
- Workflow: `Build • v0.6.1 • LLVM 21 / NDK r30`.
- NDK oficial usado no empacotamento: `https://dl.google.com/android/repository/android-ndk-r30-windows.zip`.
