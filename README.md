# xOLLVM

**LLVM 21.1.8 · Android NDK r30 · C/C++ obfuscation**

O **xOLLVM** estende LLVM/Clang com passes de obfuscação para código C e C++. O projeto reúne transformações de fluxo de controle, expressões, strings, acessos a dados, chamadas indiretas e virtualização de funções.

A linha de desenvolvimento documentada nesta página está na branch **[Archaic](https://github.com/YanRhell/xollvm-ndk/tree/Archaic)**. Para usar os recursos descritos aqui, confira essa branch e os workflows associados.

> **Importante:** os pacotes publicados são toolchains para sistemas host. Eles não são bibliotecas Android já compiladas para todas as ABIs. Compile e valide cada ABI do aplicativo separadamente.

---

## Sumário

- [Visão geral](#visão-geral)
- [Documentação](#documentação)
- [Início rápido](#início-rápido)
- [Recursos](#recursos)
- [Backends de chamadas indiretas](#backends-de-chamadas-indiretas-icall)
- [Builds e releases](#builds-e-releases)
- [Compatibilidade e limitações](#compatibilidade-e-limitações)
- [Estrutura do projeto](#estrutura-do-projeto)
- [Licença](#licença)

## Visão geral

| Item | Referência |
|---|---|
| Branch de desenvolvimento | [`Archaic`](https://github.com/YanRhell/xollvm-ndk/tree/Archaic) |
| LLVM upstream | `llvmorg-21.1.8` |
| Android NDK de referência | `r30` |
| Build 0.2 | [Release `v0.2.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.2.0) |
| Build 0.3 | [Workflow de compilação](https://github.com/YanRhell/xollvm-ndk/actions/workflows/21-build-v0.3.yml) |

O projeto distribui toolchains integradas e plugins carregáveis. A disponibilidade de cada pacote, plataforma e arquitetura deve ser conferida nos artefatos da execução correspondente.

## Documentação

| Objetivo | Guia |
|---|---|
| Compilar e integrar ao Android Studio | [Build e instalação](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/BUILD.md) |
| Anotações, parâmetros e opções de linha de comando | [Guia do usuário](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/USER.md) |
| Perfis de compilação | [Perfis](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/PERFIS.md) |
| Arquitetura dos passes de chamadas | [Calls](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/CALLS.md) |
| `icall`, `indbr` e `indgv` | [Passes indiretos](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/INDIRECT.md) |
| Function Partitioning | [Particionamento de funções](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/FUNCTION_PARTITIONING.md) |
| Function Outline | [Extração de blocos para helpers](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/FUNCTION_OUTLINE.md) |
| Shuffle Operations | [Embaralhamento de operações](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/SHUFFLE_OPERATIONS.md) |
| Struct Access | [Acessos a structs](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/STRUCT_ACCESS.md) |
| Alias Access | [Acessos por aliases](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/ALIAS_ACCESS.md) |
| Basic Block Duplication | [Duplicação de blocos](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/BASIC_BLOCK_DUPLICATION.md) |
| Strings, chamadas e anti-decompiler | [Revisão técnica](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/STRING_CALL_SECURITY_REVIEW.md) |
| Marcação do binário | [Binary Watermarking](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/BINARY_WATERMARKING.md) |
| Regressões e validações | [Testes](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/TESTS.md) |
| Índice técnico | [Documentação de desenvolvimento](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/README.md) |
| Auditoria e limitações conhecidas | [Auditoria da fase 1](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/PHASE1_AUDIT.md) |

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

No CMake do Android, mantenha cada par `SHELL:-mllvm <opção>` separado. Consulte o [Guia do usuário](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/USER.md) para escopo, parâmetros, exclusões, seeds e regras de compatibilidade.

## Recursos

Os passes podem ser combinados conforme a função, o escopo e as regras de compatibilidade documentadas.

| Área | Passes | Finalidade |
|---|---|---|
| Expressões e constantes | `mba`, `constenc`, `substitution`, `shuffle` | Reescrita de operações, proteção de constantes elegíveis e diversificação de instruções. |
| Fluxo de controle | `bcf`, `flattening`, `split`, `indbr` | Alteração da estrutura do grafo de controle e indirecionamento de branches. |
| Chamadas | `fw`, `icall`, `vcall` | Wrappers por call site, chamadas indiretas e despacho virtual. |
| Strings e dados | `strenc`, `indgv`, `structaccess`, `aliasaccess` | Criptografia de strings elegíveis e indirecionamento de acessos a dados. |
| Estrutura de funções | `fpart`, `foutline`, `fmerge`, `bbdup` | Particionamento, extração, combinação e duplicação de estruturas elegíveis. |
| Proteção e virtualização | `vm`, `adec`, `shield`, `sdiff` | Virtualização de funções elegíveis e transformações voltadas à análise/decompilação. |

**Binary Watermarking** oferece duas etapas distintas: `-obf-watermark` pode inserir uma mensagem no código compilado; `utils/binary_watermark.py` grava ou verifica metadados pós-link na seção `.xollvm`.

A presença de um pass nesta lista não significa que ele seja aplicado automaticamente. A seleção é feita por anotação, pragma ou opções globais, respeitando as condições de elegibilidade de cada transformação.

## Backends de chamadas indiretas (`icall`)

A Build 0.3 amplia os backends de `icall`. Os modos anteriores continuam disponíveis.

| Modo | Funcionamento | Observações |
|---|---|---|
| `resolver` | Resolver runtime privado por função, com despacho por ID. | `cache` opcional; é o modo padrão documentado. |
| `table` | Tabela de offsets relativos codificados. | Aceita `scope=function` ou `scope=module`. |
| `dual` | Divide o offset relativo em duas shares XOR armazenadas separadamente e reconstruídas no call site. | Também aceita os aliases `dual-share` e `dualshare`; exige `scope=function`. |
| `polymorphic` | Resolver com topologia variável por função: cadeia de branches com destinos permutados ou árvore binária de faixas de IDs. | Exige `scope=function`; não usa o cache do resolver. |
| `percallsite` | Cada call site recebe tabela, chave, inicializador/guard e decodificação próprios. | Exige `scope=function`; aumenta a quantidade de estado e trabalho de inicialização. |

Regras importantes:

- `resolver`, `dual`, `polymorphic` e `percallsite` exigem `scope=function`.
- `scope=module` é suportado por `mode=table`.
- O parâmetro `cache` só altera o comportamento de `mode=resolver`.
- `dual` e `percallsite` acrescentam operações de memória; não são opções de overhead mínimo.
- Os modos alteram a representação e o despacho, mas não removem as referências aos símbolos de destino do binário. As shares XOR não equivalem a criptografia forte.

Exemplo:

```cpp
OBF("icall(prob=100,mode=polymorphic,scope=function)")
int executar(int valor) {
    return valor + 1;
}
```

Para os detalhes internos, custos e limitações, consulte [docs/INDIRECT.md](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/INDIRECT.md) e [docs/CALLS.md](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/CALLS.md).

## Builds e releases

### Build 0.3 — LLVM 21 / Android NDK r30

A Build 0.3 compila o estado da branch `Archaic` e reutiliza a matriz de toolchains. Ela inclui os novos backends `dual`, `polymorphic` e `percallsite` de `icall`, junto com os casos de regressão, gates de IR e documentação relacionados.

- [Abrir workflow Build 0.3](https://github.com/YanRhell/xollvm-ndk/actions/workflows/21-build-v0.3.yml)
- [Ver execuções do GitHub Actions](https://github.com/YanRhell/xollvm-ndk/actions?query=branch%3AArchaic)

A publicação de `v0.3.0` ocorre pelo job de release depois que os builds necessários terminam com sucesso. Uma execução manual do workflow compila os artefatos, mas não solicita por si só a publicação da release.

### Build 0.2 — LLVM 21 / Android NDK r30

A Build 0.2 é a versão publicada anterior e oferece:

- Toolchains para Windows x64, Linux x86_64, Linux ARM64 e macOS ARM64.
- Plugin carregável para Linux x86_64 e macOS ARM64.
- Toolchain Windows com triple padrão `x86_64-w64-windows-gnu`, voltada à integração com Android Studio/NDK r30.
- Manifesto `SHA256SUMS.txt` para conferir a integridade dos arquivos.

Links:

- [Release `v0.2.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.2.0)
- [Workflow Build 0.2](https://github.com/YanRhell/xollvm-ndk/actions/workflows/20-build-v0.2.yml)
- [Workflow Windows NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/11-build-windows-ndk-r30.yml)
- [Workflow reutilizável de toolchain e plugins](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/.github/workflows/10-build-reusable.yml)

## Compatibilidade e limitações

- A base LLVM desta linha é `llvmorg-21.1.8`; o Android NDK de referência é r30.
- O pacote Windows com triple GNU é o indicado para a integração Windows/Android Studio documentada.
- Toolchains host não são bibliotecas Android prontas. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- Os smoke tests verificam a compilação e os caminhos básicos do pipeline. Eles não substituem testes runtime de todos os modos, combinações de passes, ABIs, LTO ou aplicações reais.
- `vm` não deve ser combinado com `flattening` ou `indbr` na mesma função.
- Passes com transformação estrutural podem aumentar tamanho do binário, tempo de compilação e custo de execução. Aplique-os seletivamente e meça o resultado no aplicativo de destino.
- Ofuscação e watermark não substituem validação de segurança, proteção de segredos, assinatura de código ou controles no servidor.

## Estrutura do projeto

| Caminho | Conteúdo |
|---|---|
| `include/` | Interfaces, opções e configurações dos passes. |
| Arquivos `.cpp` na raiz | Implementações dos passes e componentes do pipeline. |
| `registration/` | Registro do plugin e integração com LLVM. |
| `profiles/` | Perfis de compilação. |
| `utils/` | Ferramentas, casos de teste e gates de validação. |
| `.github/workflows/` | CI, builds e publicação de releases. |
| `.github/RELEASE_NOTES_*.md` | Notas das versões. |
| `docs/` | Guias de uso, arquitetura e auditorias. |

## Licença

Consulte o arquivo [LICENSE](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/LICENSE) e preserve os avisos e licenças de terceiros.
