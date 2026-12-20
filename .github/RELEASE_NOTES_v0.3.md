# xOLLVM Build 0.3 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains e plugins compilados a partir da branch `Archaic`, no commit apontado pela tag `v0.3.0`. É uma atualização sobre a Build 0.2, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

## Novidades desta versão

### Chamadas indiretas — `icall`

- **`mode=dual` (dual-share)** — divide cada offset relativo do ponteiro em duas shares XOR armazenadas em globals privados separados. O inicializador preenche as duas partes em runtime e o call site as reconstrói com dois loads voláteis. O alias `dual-share` também é aceito.
- **`mode=polymorphic`** — substitui o despacho por `switch` por um resolver privado cuja topologia varia por função: cadeia de comparações/branches com a ordem dos destinos permutada ou árvore binária balanceada de faixas de IDs.
- **`mode=percallsite`** — cria uma tabela de um único destino, chave, inicializador/guard e decodificação independentes para cada call site. Chamadas diferentes não compartilham a mesma tabela ou chave.

Os modos `dual`, `polymorphic` e `percallsite` exigem `scope=function`. O parâmetro `cache` só se aplica a `mode=resolver`; `scope=module` continua disponível para `mode=table`. Os modos anteriores `resolver` e `table` foram preservados.

Essas estratégias mudam a representação e o fluxo de resolução das chamadas, mas não removem as referências aos símbolos de destino do binário. `dual` e `percallsite` adicionam loads/armazenamento; `percallsite` também cria mais tabelas e inicializadores. Não são garantias de criptografia forte nem de ausência de overhead.

### Testes e documentação

- Novos casos de regressão e gates de IR para os modos `dual`, `polymorphic` e `percallsite`.
- Cobertura de reconstrução das shares, inicialização sincronizada, isolamento por função e formas de despacho polimórfico.
- Documentação atualizada em `README.md`, `docs/CALLS.md`, `docs/INDIRECT.md` e `docs/USER.md`.

O pass `vcall` continua disponível com seu comportamento anterior; não houve alteração de implementação desse pass neste delta em relação à Build 0.2.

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

Os jobs compilam as toolchains e plugins e executam os smoke tests do workflow reutilizável: transformação por anotação, validação do IR com `opt -passes=verify` e teste do hook de compilação do Clang quando aplicável. O job Windows NDK também verifica o triple padrão GNU. Os novos casos/gates de IR estão no harness de regressão do repositório; os smoke tests de empacotamento não equivalem à validação runtime completa de todas as combinações.

## Integridade

O asset `SHA256SUMS.txt` contém os hashes SHA-256 dos arquivos publicados. Verifique os pacotes antes de extrair ou instalar.

## Compatibilidade e limitações

- LLVM upstream: `llvmorg-21.1.8`.
- Android NDK de referência: r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Os pacotes são toolchains host; não são bibliotecas Android já compiladas para cada ABI. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- A release não afirma benchmarks nem validação runtime completa dos novos modos de `icall`.

## Origem

- Branch: `Archaic`.
- Tag: `v0.3.0`.
- Workflow: [Build • v0.3 • LLVM 21 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/21-build-v0.3.yml).
