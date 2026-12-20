# xOLLVM Build 0.2 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains gerados pelo workflow **Build 0.2** da branch `Archaic`.

## Pacotes

- **Windows x64** — distribuição LLVM/Clang com xOLLVM integrado.
- **Linux x86_64** — distribuição LLVM/Clang com xOLLVM integrado.
- **Linux ARM64** — distribuição LLVM/Clang com xOLLVM integrado.
- **macOS ARM64** — distribuição LLVM/Clang com xOLLVM integrado.
- **Windows / Android NDK r30** — distribuição Windows com triple padrão `x86_64-w64-windows-gnu`, voltada à integração com Android Studio.
- **Plugins carregáveis** — `Obfuscator.so` para Linux x86_64 e `Obfuscator.dylib` para macOS ARM64.

Todos os pacotes integrados incluem Clang, `opt` e `llvm-objcopy` conforme a distribuição do workflow. Os arquivos são identificados pelo sistema e versão LLVM no nome.

## Verificações do workflow

Cada build executa um smoke test de anotação/ofuscação, verifica o IR resultante com `opt -passes=verify` e testa o hook de compilação do Clang quando aplicável. Isso valida a compilação e os caminhos básicos do pipeline; não substitui a suíte completa de runtime, testes de ABI Android, benchmarks ou testes em projetos reais.

## Integridade

O asset `SHA256SUMS.txt` contém os hashes SHA-256 dos demais arquivos da release. Verifique os pacotes antes de extrair ou instalar.

## Compatibilidade

- LLVM upstream: `llvmorg-21.1.8`.
- Android NDK de referência: r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Um toolchain host não significa que todas as ABIs Android foram compiladas ou validadas nesta release. Teste cada ABI e aplicação de destino separadamente.

## Origem

- Branch: `Archaic`.
- Workflow: [Build 0.2 — LLVM 21.1.8](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21.yml).
