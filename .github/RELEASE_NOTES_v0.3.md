# xOLLVM Build 0.3 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains e plugins compilados a partir da branch `Archaic`, no commit apontado pela tag `v0.3.0`. É uma atualização sobre a Build 0.2, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

## Novidades desta versão

### Passes indiretos independentes

`indbr`, `icall` e `indgv` são implementações próprias da linha `Archaic`. Nenhum dos três usa `EncryptedPtrTable`, pool compartilhado, resolver runtime comum ou `dlopen`/`dlsym`.

- **`indbr`** — converte branches elegíveis em `indirectbr`, com células locais e máscara derivada em runtime. Loops são ignorados por padrão (`loops=include` é opt-in). `scope=module` é rejeitado.
- **`icall`** — converte `call`/`invoke` diretos elegíveis através de uma tabela embaralhada com decoys e índice ofuscado. `level=1` usa encoding relativo estático; `level=2/3` preenchem a tabela no construtor `.init_array` e aplicam máscara de runtime. `external=include` resolve imports no construtor. Os parâmetros legados `mode` e `cache` não selecionam backends.
- **`indgv`** — substitui referências elegíveis a globais por lookup em tabela embaralhada com decoys, índice MBA e decode não-linear por site. `level=2/3` preenchem a tabela no construtor `.init_array`. `scope=module` compartilha uma tabela. TLS, aliases, EH e usos especiais permanecem diretos.

Essas transformações mudam a representação de branches, chamadas e acessos a dados. Elas não removem os símbolos de destino do binário e não constituem criptografia.

### Testes e documentação

- Casos de regressão e gates de IR para `indbr`, `icall` e `indgv`.
- Documentação atualizada em `README.md`, `docs/CALLS.md`, `docs/INDIRECT.md` e `docs/USER.md`.

O pass `vcall` continua disponível com seu comportamento anterior.

## Pacotes

A matriz de toolchains gera:

- **Windows x64** — LLVM/Clang com xOLLVM integrado.
- **Linux x86_64** — LLVM/Clang com xOLLVM integrado.
- **Linux ARM64** — LLVM/Clang com xOLLVM integrado.
- **macOS ARM64** — LLVM/Clang com xOLLVM integrado.
- **Windows / Android NDK r30** — toolchain Windows com triple padrão `x86_64-w64-windows-gnu`, voltada à integração com Android Studio.
- **Plugins carregáveis** — `Obfuscator.so` para Linux x86_64 e `Obfuscator.dylib` para macOS ARM64.

Os pacotes Linux desta release recebem nomes distintos por arquitetura (`linux-x86_64` e `linux-arm64`) para evitar colisões ao reunir os artefatos.

## Verificações do workflow

Os jobs compilam as toolchains e plugins e executam os smoke tests do workflow reutilizável: transformação por anotação, validação do IR com `opt -passes=verify` e teste do hook de compilação do Clang quando aplicável. O job Windows NDK também verifica o triple padrão GNU. Os casos/gates de IR estão no harness de regressão do repositório; os smoke tests de empacotamento não equivalem à validação runtime completa de todas as combinações.

## Integridade

O asset `SHA256SUMS.txt` contém os hashes SHA-256 dos arquivos publicados. Verifique os pacotes antes de extrair ou instalar.

## Compatibilidade e limitações

- LLVM upstream: `llvmorg-21.1.8`.
- Android NDK de referência: r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Os pacotes são toolchains host; não são bibliotecas Android já compiladas para cada ABI. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- A release não afirma benchmarks nem validação runtime completa dos passes indiretos.

## Origem

- Branch: `Archaic`.
- Tag: `v0.3.0`.
- Workflow: [Build • v0.3 • LLVM 21 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/21-build-v0.3.yml).
