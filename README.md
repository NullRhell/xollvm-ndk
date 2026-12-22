# xOLLVM

**LLVM 21.1.8 · Android NDK r30 · C/C++ obfuscation**

O **xOLLVM** estende LLVM/Clang com passes de ofuscação para código C e C++. Esta branch (`main`) contém o ofuscador alinhado ao Android NDK r30 / LLVM 21.1.8: transformações de fluxo de controle, expressões, strings, chamadas indiretas, acessos indiretos a globais e virtualização de funções.

> **Importante:** os pacotes publicados são toolchains para sistemas host. Eles não são bibliotecas Android já compiladas para todas as ABIs. Compile e valide cada ABI do aplicativo separadamente.

---

## Sumário

- [Visão geral](#visão-geral)
- [Documentação](#documentação)
- [Início rápido](#início-rápido)
- [Recursos](#recursos)
- [Builds](#builds)
- [Compatibilidade e limitações](#compatibilidade-e-limitações)
- [Estrutura do projeto](#estrutura-do-projeto)
- [Licença](#licença)

## Visão geral

| Item | Referência |
|---|---|
| Branch padrão | [`main`](https://github.com/YanRhell/xollvm-ndk/tree/main) |
| LLVM upstream | `llvmorg-21.1.8` |
| Android NDK de referência | `r30` |
| Build LLVM 21 | [Workflow Build • LLVM 21](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21.yml) |
| Toolchain Windows NDK | [Workflow Build • LLVM 21 • Windows NDK](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21-win-ndk.yml) |

O projeto pode ser compilado como extensão estática dentro de `clang`/`opt` ou como plugin carregável (`Obfuscator.so` / `.dylib`) em Linux e macOS.

A branch [`Archaic`](https://github.com/YanRhell/xollvm-ndk/tree/Archaic) avança em paralelo com passes e backends adicionais. Os guias desta branch descrevem apenas o que existe em `main`.

## Documentação

| Objetivo | Guia |
|---|---|
| Compilar e integrar | [docs/BUILD.md](docs/BUILD.md) |
| Anotações, parâmetros e opções de linha de comando | [docs/USER.md](docs/USER.md) |
| Arquitetura e manutenção | [docs/DEV.md](docs/DEV.md) |
| `indbr`, `icall` e `indgv` | [docs/INDIRECT.md](docs/INDIRECT.md) |
| Function merging | [docs/FMERGE.md](docs/FMERGE.md) |
| Virtualização | [docs/VM.md](docs/VM.md) |
| Seleção de TU inteira (`-obf-all` / `-obf-default`) | [docs/whole-program.md](docs/whole-program.md) |
| Testes | [docs/TESTS.md](docs/TESTS.md) |
| Referência rápida de anotações | [docs/obf_annotations.h](docs/obf_annotations.h) |

## Início rápido

A ofuscação pode ser selecionada por função com `annotate`:

```cpp
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("mba,bcf,substitution")
int calcular(int valor) {
    int resultado = valor * 3 + 7;

    for (int i = 0; i < valor; ++i)
        resultado += (i ^ resultado);

    return resultado;
}
```

Para ativar o pipeline globalmente na compilação, use as opções do driver LLVM:

```cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=mba,bcf,indbr,icall,indgv,strenc"
)
```

No CMake do Android, mantenha cada par `SHELL:-mllvm <opção>` separado. Funções marcadas com `noobf` ou `obf: none` ficam de fora. `-obf-exclude` remove o default por substring do nome de linkage; anotações `obf:` explícitas continuam valendo.

Consulte o [Guia do usuário](docs/USER.md) para escopo, parâmetros, exclusões, seeds e regras de compatibilidade.

## Recursos

Os passes podem ser combinados conforme a função, o escopo e as regras de compatibilidade documentadas.

| Área | Passes | Finalidade |
|---|---|---|
| Expressões e constantes | `mba`, `constenc`, `substitution`, `sdiff` | Reescrita de operações, proteção de constantes elegíveis e difusão semântica. |
| Fluxo de controle | `bcf`, `flattening`, `split`, `indbr` | Alteração do CFG e indireção de branches. |
| Chamadas | `icall`, `vcall` | Chamadas indiretas e despacho por tabela virtual sintética. |
| Strings e dados | `strenc`, `indgv` | Criptografia de strings elegíveis e indireção de acessos a globais. |
| Estrutura de funções | `fmerge` | Combinação de funções elegíveis em super-funções. |
| Proteção e virtualização | `vm`, `adec`, `shield` | Virtualização, anti-decompiler e barreiras contra otimização posterior. |

A presença de um pass nesta lista não significa aplicação automática. A seleção é feita por anotação, `-obf-default` ou `-obf-all`, respeitando a elegibilidade de cada transformação.

## Builds

Os workflows desta branch são disparo manual (`workflow_dispatch`):

- [Build • LLVM 21](.github/workflows/build-llvm21.yml) — reutiliza [Build • Reusable](.github/workflows/build.yml) com `llvmorg-21.1.8`.
- [Build • LLVM 21 • Windows NDK](.github/workflows/build-llvm21-win-ndk.yml) — toolchain Windows com triple padrão `x86_64-w64-windows-gnu`.

Instruções locais, inclusive o plugin nativo no Termux, estão em [docs/BUILD.md](docs/BUILD.md).

## Compatibilidade e limitações

- A base LLVM desta linha é `llvmorg-21.1.8`; o Android NDK de referência é r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Toolchains host não são bibliotecas Android prontas. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- Os smoke tests verificam a compilação e os caminhos básicos do pipeline. Eles não substituem testes runtime de todos os modos, combinações de passes, ABIs, LTO ou aplicações reais.
- `vm` não deve ser combinado com `flattening` ou `indbr` na mesma função.
- Passes com transformação estrutural podem aumentar tamanho do binário, tempo de compilação e custo de execução. Aplique-os seletivamente e meça o resultado no aplicativo de destino.
- Ofuscação não substitui validação de segurança, proteção de segredos, assinatura de código ou controles no servidor.

## Estrutura do projeto

| Caminho | Conteúdo |
|---|---|
| `include/` | Interfaces, opções e configurações dos passes. |
| Arquivos `.cpp` na raiz e `ADec/` | Implementações dos passes e componentes do pipeline. |
| `registration/` | Registro no PassBuilder (`PluginEntry.cpp`, `ObfPasses.inc`). |
| `aes_stub/` | Stub AES-CTR compilado para bitcode e embutido no passe. |
| `utils/` | Runner de testes, gates de IR, programas e ferramentas. |
| `scripts/` | Scripts auxiliares de build (`build-termux.sh`). |
| `.github/workflows/` | Builds manuais da toolchain e do plugin. |
| `docs/` | Guias de uso, arquitetura e testes. |

## Licença

Consulte o arquivo [LICENSE](LICENSE) e preserve os avisos e licenças de terceiros.
