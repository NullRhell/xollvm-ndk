# xOLLVM Build 0.3 — LLVM 21.1.8 / Android NDK r30

Esta release compila o estado atual da branch `Archaic` no commit associado à tag `v0.3.0`.

## Novidades desta versão

### Chamadas indiretas — icall

- **resolver** — resolução privada por função, com opção de cache atômico.
- **table** — tabela de ponteiros relativos codificados.
- **dual / dual-share** — representação dividida em duas shares independentes, reconstruída no callsite.
- **polymorphic** — seleciona por função uma topologia de resolução em cadeia de branches ou árvore de faixas.
- **percallsite** — tabela, chave, inicialização e decodificação independentes em cada callsite.

Os modos `dual`, `polymorphic` e `percallsite` requerem `scope=function`. `cache` é aplicável ao modo `resolver`; os outros modos não usam esse cache.

### Chamadas virtuais — vcall

Inclui as opções de configuração para opacidade de nomes de vtables, entradas decoy, variação de índices por callsite, força de codificação dos índices, merge de vtables e codificação da tabela.

### Outras atualizações

- Documentação de arquitetura e uso dos modos de chamadas.
- Casos de teste e gates para os novos caminhos de `icall`.
- Preservação dos modos anteriores e da matriz de toolchains LLVM 21.1.8 / NDK r30.

## Pacotes

A matriz gera toolchains para Windows x64, Linux x86_64, Linux ARM64 e macOS ARM64, além do pacote Windows com triple padrão GNU para integração com Android Studio/NDK r30. Também gera plugins carregáveis para Linux x86_64 e macOS ARM64.

## Verificações do workflow

Os jobs compilam as toolchains e plugins e executam os smoke tests definidos no workflow reutilizável, incluindo verificação do IR e do hook de compilação quando aplicável. Esses testes demonstram a compilação e os caminhos básicos do pipeline; não representam validação runtime completa de todos os modos de ofuscação, de todas as ABIs Android ou de aplicações reais.

## Integridade

O asset `SHA256SUMS.txt` contém os hashes SHA-256 dos arquivos publicados. Verifique os pacotes antes de extrair ou instalar.

## Compatibilidade e limitações

- LLVM upstream: `llvmorg-21.1.8`.
- Android NDK de referência: r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Os pacotes host não são, por si só, bibliotecas Android compiladas para cada ABI. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- A release não afirma benchmarks nem validação runtime completa dos novos modos.

## Origem

- Branch: `Archaic`.
- Commit de origem: `05d42f430ef822d4f01e21e3584ee9a61611d078`.
- Workflow: [Build 0.3 — LLVM 21.1.8 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21-v03.yml).
