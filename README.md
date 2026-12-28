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
- [Passes indiretos sem tabela compartilhada](#passes-indiretos-sem-tabela-compartilhada)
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
| Build 0.3 | [Release `v0.3.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.3.0) |
| Build 0.4 | [Release `v0.4.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.4.0) |
| Build 0.5 | [Workflow de compilação](https://github.com/YanRhell/xollvm-ndk/actions/workflows/23-build-v0.5.yml) |
| Build 0.7 (atual) | [Release `v0.7.0`](https://github.com/NullRhell/xollvm-ndk/releases/tag/v0.7.0) |

O projeto distribui toolchains integradas e plugins carregáveis. A disponibilidade de cada pacote, plataforma e arquitetura deve ser conferida nos artefatos da execução correspondente.

## Documentação

| Objetivo | Guia |
|---|---|
| Compilar e integrar ao Android Studio | [Build e instalação](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/BUILD.md) |
| Termux / Android ARM64 (`linux-aarch64`) | [NDK no Termux](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/TERMUX.md) |
| Anotações, parâmetros e opções de linha de comando | [Guia do usuário](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/USER.md) |
| Perfis de compilação | [Perfis](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/PERFIS.md) |
| Arquitetura dos passes de chamadas | [Calls](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/CALLS.md) |
| `icall`, `indbr` e `indgv` | [Passes indiretos](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/INDIRECT.md) |
| Function Partitioning | [Particionamento de funções](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/FUNCTION_PARTITIONING.md) |
| Function Outline | [Extração de blocos para helpers](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/FUNCTION_OUTLINE.md) |
| `outline` / `bogusfuncs` | [Guia do usuário](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/USER.md#outline) |
| Export stub | [Guia do usuário — stub](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/USER.md#stub) |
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
| Expressões e constantes | `mba`, `constenc`, `substitution`, `shuffle`, `cmpobf` | Reescrita de operações, proteção de constantes elegíveis, diversificação de instruções e ofuscação de comparações inteiras (`cmpobf` / `cmp-obf` / `cmp`). `mba(poly=1)` / `preset=high|max` acrescenta polinômios de permutação invertíveis e MBA não linear sobre valores vivos. |
| Fluxo de controle | `bcf`, `flattening`, `split`, `indbr` | Alteração da estrutura do grafo de controle e indirecionamento de branches. `flattening` aceita `level`, `dispatchers` e `mba_state` para CFF multi-dispatcher com atualização MBA do estado e, em `mba_state=1`, estado runtime encadeado. `indbr(level=3)` / `indbr(stateful=1)` chaveia cada salto com esse estado. |
| Chamadas | `fw`, `icall`, `vcall` | Wrappers por call site, chamadas indiretas e despacho virtual. |
| Strings e dados | `strenc`, `indgv`, `structaccess`, `aliasaccess`, `rodatasplit`, `varsplit`, `dataobf`, `stackobf` | Criptografia de strings (`strenc(mode=stack,zeroize=1)` decifra em alloca local e zera com stores volatile), indirecionamento de acessos, fatiamento de tabelas `.rodata`, split de variáveis locais e frame de stack espalhado (`stackobf` / `stack-obf` / `stackframe`: arena, SP dinâmico e slots opacos). |
| Estrutura de funções | `fpart`, `foutline`, `outline`, `bogusfuncs`, `fmerge`, `bbdup`, `stub` | Particionamento, extração, combinação e duplicação de estruturas elegíveis. `stub` (`exportstub`) isola o corpo de funções exportadas (`JNI_OnLoad`, `Java_*`) num símbolo interno oculto e deixa o export como trampolim. `outline` (`func-outline`, `funcoutline`) extrai blocos elegíveis para helpers `internal noinline` `.obf.out.<hex>` (`prob`, `min_insts`, `max_outlines`). `bogusfuncs` (`bogus-funcs`, `bogusfunc`) gera decoys `.obf.aux.<hex>` ancorados por um ramo opaco falso em runtime (`count`, `prob`). |
| Proteção e virtualização | `vm`, `adec`, `shield`, `sdiff` | Virtualização de funções elegíveis e transformações voltadas à análise/decompilação. |
| Marca por função | `watermark` | Planta um texto em claro no corpo da função anotada, visível no pseudocódigo e nas xrefs do IDA/Ghidra. |

**Binary Watermarking** oferece três etapas distintas: `-obf-watermark` insere uma mensagem de módulo no código compilado; `obf: watermark` ancora um texto em claro dentro de cada função anotada; `utils/binary_watermark.py` grava ou verifica metadados pós-link na seção `.xollvm`.

A presença de um pass nesta lista não significa que ele seja aplicado automaticamente. A seleção é feita por anotação, pragma ou opções globais, respeitando as condições de elegibilidade de cada transformação.

## Passes indiretos

`indbr`, `icall` e `indgv` têm implementações independentes. Nenhum dos
três inclui ou utiliza `EncryptedPtrTable`.

- `indbr`: converte branches elegíveis em `indirectbr`. Em ELF de 64 bits o
  destino é recuperado de uma tabela embaralhada de offsets relativos
  intra-função, sem `blockaddress` no corpo da função; EH, blocos
  inalcançáveis e loops são ignorados por padrão (`loops=include` é opt-in).
  Em `level=3` (ou `stateful=1`) o decode depende de um estado runtime
  encadeado, de modo que a tabela sozinha não revela o destino.
- `icall`: converte chamadas diretas elegíveis em chamadas indiretas através
  de uma tabela embaralhada com entradas decoy e índice ofuscado.
  `level=1` usa tabela relativa estática; `level=2` (padrão) e `level=3`
  inicializam e remascaram a tabela em runtime via `.init_array`.
  `scope=module` (padrão) compartilha a tabela; `scope=function` isola por
  função. `external=include` resolve imports no construtor. Loops são
  ignorados por padrão (`loops=include` é opt-in e `maxSites` limita o custo).
- `indgv`: substitui referências elegíveis a globais por lookup em tabela
  embaralhada com decoys e decode não-linear por site; constantes agregadas e
  ConstantExpr suportadas são materializadas, enquanto aliases/EH ficam diretos.

O `icall` exige ponteiros integrais de 64 bits. Destinos definidos precisam
de linkage local ou visibilidade ELF não-default, salvo `local=true` com
`dso_local`. Imports só entram com `external=include`. Varargs, intrinsics,
chamadas já indiretas, `musttail` e `callbr` permanecem inalterados. Os
parâmetros legados `mode` e `cache` não selecionam backends alternativos.

Consulte [docs/INDIRECT.md](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/INDIRECT.md)
e [docs/CALLS.md](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/CALLS.md)
para os detalhes de elegibilidade, limitações, compatibilidade e custos.

## Builds e releases

### Build 0.7 — LLVM 21 / Android NDK r30

A Build 0.7, compilada a partir da branch `Archaic`, liga **por padrão** um conjunto de reforços que antes eram opt-in. Todos preservam a semântica e foram verificados por equivalência de runtime (saída obfuscada idêntica ao baseline) em `-O0` e `-O3` no LLVM 21.1.8, incluindo a largura de recursos da VM (casts, varargs, `float`, `i64`, GEP, `switch`, memória, multi-função).

| Pass | O que passou a ser padrão |
|---|---|
| `substitution` | Identidade runtime-opaca tecida nos dois operandos das identidades aritméticas, para o otimizador não reverter a substituição. |
| `constenc` (e famílias que reconstroem constantes) | Reconstrução **não linear** que sobrevive a `-O3` — a constante deixa de aparecer no binário otimizado. |
| `flattening` | `FakeTransitions` ligado: transições falsas entre casos do dispatcher. |
| `mba` | Zeros de runtime **não lineares** `input-derived` + pool `SLE` (resistentes a SMT e a bancos de padrões). |
| `fmerge` | `launderSel`: seletores de call-site carregados de um global → derrota a devirtualização do merge. |

Para restaurar a saída byte-idêntica anterior, desligue por anotação: `mba(inputZero=0,sle=0)`, `fmerge(launder=0)`. O endurecimento da VM (`keyedDispatch`/`superOps`) permanece opt-in — ative com `vm(keyedDispatch=1,superOps=1)`.

- [Release `v0.7.0`](https://github.com/NullRhell/xollvm-ndk/releases/tag/v0.7.0)
- [Notas da versão](https://github.com/NullRhell/xollvm-ndk/blob/Archaic/.github/RELEASE_NOTES_v0.7.md)
- [Execuções do GitHub Actions](https://github.com/NullRhell/xollvm-ndk/actions?query=branch%3AArchaic)

As toolchains completas (Windows/Linux/macOS) e o NDK empacotado são geradas pelo workflow de build na `Archaic`, como nas builds anteriores.

### Termux — NDK r30 para Android ARM64

O workflow [Build • Termux NDK • aarch64](https://github.com/NullRhell/xollvm-ndk/actions/workflows/build-termux.yml) cruza o mesmo LLVM 21.1.8 e os mesmos passes da `Archaic` para o host `aarch64-linux-android24` e empacota o NDK r30 em `toolchains/llvm/prebuilt/linux-aarch64/`. Dispare-o com **Run workflow**; `publish_release` anexa `xollvm-ndk-termux-aarch64.tar.xz` a uma GitHub Release.

No Termux:

```bash
pkg update
pkg install tar xz-utils coreutils make python
sha256sum -c xollvm-ndk-termux-aarch64.tar.xz.sha256
tar -xf xollvm-ndk-termux-aarch64.tar.xz
export ANDROID_NDK_HOME="$PWD/android-ndk-r30"
export PATH="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-aarch64/bin:$PATH"

clang++ --target=aarch64-linux-android24 -O2 \
  -mllvm -enable-obfuscation \
  -mllvm -obf-default=mba,bcf,indbr,stackobf \
  hello.cpp -o hello
```

O smoke test completo (`clang++`, wrappers `*-android24-clang++` e `ndk-build`) está em [docs/TERMUX.md](https://github.com/YanRhell/xollvm-ndk/blob/Archaic/docs/TERMUX.md).

### Build 0.5 — LLVM 21 / Android NDK r30

A Build 0.5 compila LLVM 21.1.8 com o `indbr` PIC, os passes novos da linha `Archaic` e publica o Android NDK r30 completo para Windows, pronto para o Android Studio. A publicação de `v0.5.0` ocorre somente quando o commit em `Archaic` contém `[release-0.5]` e os jobs de toolchain, NDK e empacotamento terminam com sucesso.

- [Abrir workflow Build 0.5](https://github.com/YanRhell/xollvm-ndk/actions/workflows/23-build-v0.5.yml)
- [Ver execuções do GitHub Actions](https://github.com/YanRhell/xollvm-ndk/actions?query=branch%3AArchaic)

Uma execução manual do workflow compila os artefatos, mas não solicita por si só a publicação da release.

### Build 0.4 — LLVM 21 / Android NDK r30

A Build 0.4 permanece publicada em [`v0.4.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.4.0). O workflow correspondente aceita execução manual.

- [Release `v0.4.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.4.0)
- [Abrir workflow Build 0.4](https://github.com/YanRhell/xollvm-ndk/actions/workflows/22-build-v0.4.yml)

### Build 0.3 — LLVM 21 / Android NDK r30

A Build 0.3 permanece publicada em [`v0.3.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.3.0). O workflow correspondente aceita execução manual.

- [Release `v0.3.0`](https://github.com/YanRhell/xollvm-ndk/releases/tag/v0.3.0)
- [Abrir workflow Build 0.3](https://github.com/YanRhell/xollvm-ndk/actions/workflows/21-build-v0.3.yml)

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
