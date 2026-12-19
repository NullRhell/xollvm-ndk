# xOLLVM para Android NDK r30 (Windows)

**xOLLVM** baseado em **LLVM 21.1.8**, compilado para **Windows x64** e pronto para substituir o `clang`/`clang++` do **Android NDK r30** no **Android Studio**.

Esta versão inclui os passes indiretos **`indbr`**, **`icall`** e **`indgv`** (compatíveis com `-fPIC` no Android ARM64) e a ofuscação global por linha de comando **`-obf-default`**, com filtros `-obf-exclude` e `-obf-include` para seleção de funções.

> Repositório privado. Baseado no [xollvm](https://github.com/und3ath/xollvm) (Apache-2.0 WITH LLVM-exception).

---

## Sumário

- [Visão geral](#visão-geral)
- [Downloads (Releases)](#downloads-releases)
- [Instalação](#instalação)
- [Configuração no Android Studio](#configuração-no-android-studio)
- [Passes disponíveis](#passes-disponíveis)
- [Como ativar a ofuscação](#como-ativar-a-ofuscação)
- [Compilar novas versões pelo GitHub Actions](#compilar-novas-versões-pelo-github-actions)
- [Verificação da build](#verificação-da-build)
- [Perfis de compilação e seleção inteligente](docs/PERFIS.md)
- [Documentação técnica](docs/README.md)
- [Licença](#licença)

---

## Visão geral

- **LLVM/Clang 21.1.8** com o ofuscador xOLLVM embutido no `clang`, `clang++`, `clang-cl` e `opt` (extensão estática, sem plugin separado).
- **Target padrão `x86_64-w64-windows-gnu`**, igual ao `clang` original do NDK r30 para Windows. Isso evita que o Android Studio / CMake tratem o compilador como `clang-cl` e falhem com erros de `/TP` (flags no estilo MSVC passadas para o driver GNU).
- **Android ARM64 com `-fPIC`**: `indbr`, `icall` e `indgv` usam tabelas de ponteiros criptografadas preenchidas em tempo de execução com offsets relativos à própria tabela, sem relocations de texto (`DT_TEXTREL`) em `lib*.so`.
- **Três formas de aplicar a ofuscação**:
  1. **Por função** — `__attribute__((annotate("obf: ...")))`
  2. **Por arquivo / trecho** — `#pragma clang attribute push (...)`
  3. **Global (CLI)** — `-mllvm -obf-default="..."`

---

## Downloads (Releases)

Baixe na aba [**Releases**](../../releases) (release `v2.0-ndk-r30-llvm21`):

| Arquivo | Conteúdo | Quando usar |
|---|---|---|
| `xollvm-ndk-r30-llvm21-windows-full.7z` | Android NDK r30 completo para Windows, já com o xOLLVM instalado (raiz `android-ndk-r30/`) | Instalação do zero |
| `xollvm-r30-windows-bin-update.7z` | Apenas `toolchains/llvm/prebuilt/windows-x86_64/bin/{clang,clang++,clang-cl,opt}.exe` | Você já tem um NDK r30 com xOLLVM e só quer atualizar os binários |
| `SHA256SUMS.txt` | Somas SHA-256 dos dois `.7z` | Conferir a integridade do download |

Conferir no PowerShell:

```powershell
Get-FileHash .\xollvm-ndk-r30-llvm21-windows-full.7z -Algorithm SHA256
Get-FileHash .\xollvm-r30-windows-bin-update.7z -Algorithm SHA256
Get-Content .\SHA256SUMS.txt
```

---

## Instalação

### Opção A — NDK completo

1. Extraia `xollvm-ndk-r30-llvm21-windows-full.7z` (com 7-Zip) para uma pasta sem espaços e sem acentos, por exemplo `C:\ndk\xollvm-ndk-r30\`.
2. A pasta final deve ser `C:\ndk\xollvm-ndk-r30\android-ndk-r30\` (com `source.properties`, `toolchains\`, etc. dentro).
3. Confirme a versão:

```powershell
C:\ndk\xollvm-ndk-r30\android-ndk-r30\toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe --version
# clang version 21.1.8 ...
# Target: x86_64-w64-windows-gnu
```

### Opção B — Atualização rápida (drop-in)

1. Feche o Android Studio.
2. Extraia `xollvm-r30-windows-bin-update.7z` **dentro da raiz do seu NDK r30** (a pasta que contém `toolchains\`), substituindo os 4 arquivos em
   `toolchains\llvm\prebuilt\windows-x86_64\bin\`:
   `clang.exe`, `clang++.exe`, `clang-cl.exe`, `opt.exe`.
3. Apague as pastas `.cxx` do projeto (ou *Build > Refresh Linked C++ Projects*) para o CMake detectar o compilador novo.

> Dica: faça backup dos 4 arquivos originais antes de substituir.

---

## Configuração no Android Studio

### `app/build.gradle.kts` — apontar para o NDK com xOLLVM

```kotlin
android {
    // Caminho da pasta android-ndk-r30 extraída (use / ou \\ no Windows)
    ndkPath = "C:/ndk/xollvm-ndk-r30/android-ndk-r30"

    defaultConfig {
        externalNativeBuild {
            cmake {
                cppFlags += "-std=c++17"
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }
}
```

(Em `build.gradle` Groovy: `ndkPath "C:/ndk/xollvm-ndk-r30/android-ndk-r30"`.)

### `CMakeLists.txt` — flags de ofuscação

> **Importante (CMake 3.22.1 do Android Studio):** o CMake remove flags repetidas. Como cada opção do LLVM precisa do seu próprio `-mllvm`, escreva cada par como `"SHELL:-mllvm <flag>"` — assim o `-mllvm` não é descartado.

```cmake
cmake_minimum_required(VERSION 3.22.1)
project(minha_lib LANGUAGES C CXX)

add_library(minha_lib SHARED native-lib.cpp)
target_link_libraries(minha_lib PRIVATE log)

# Liga o pipeline de ofuscação do xOLLVM
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
)

# (Opcional) Ofuscar TODAS as funções do projeto de uma vez:
# target_compile_options(minha_lib PRIVATE
#     "SHELL:-mllvm -enable-obfuscation"
#     "SHELL:-mllvm -obf-default=mba,bcf,indbr,icall,indgv,strenc"
#     "SHELL:-mllvm -obf-exclude=Java_,JNI_"
# )

# (Opcional) Build reproduzível:
# target_compile_options(minha_lib PRIVATE "SHELL:-mllvm -obf-seed=1")
```

Sem `-mllvm -enable-obfuscation`, o compilador funciona como um Clang normal e nenhuma ofuscação é aplicada.

---

## Passes disponíveis

São **16 passes**. Os parâmetros entre parênteses são opcionais.

| ID | Nome | O que faz |
|---|---|---|
| `mba` | Mixed Boolean-Arithmetic | Reescreve expressões inteiras como equivalentes MBA (`mba(prob=70,maxDepth=3)`, `preset=light\|medium\|high\|max`). |
| `constenc` | Constant encryption | Criptografa constantes inteiras/ponto flutuante em materializações opacas em tempo de execução. |
| `substitution` | Instruction substitution | Troca instruções por sequências equivalentes mais complexas (`substitution(loop=2)`). |
| `split` | Basic block split | Divide blocos básicos para aumentar a complexidade do grafo. |
| `bcf` | Bogus control flow | Insere predicados opacos e caminhos falsos. |
| `flattening` | CFG flattening | Transforma o fluxo de controle em um dispatcher (`switch`). |
| `vcall` | Virtual call | Virtualiza chamadas diretas através de vtables sintéticas. |
| `sdiff` | Semantic diffusion | Mascaramento com slots voláteis resistente a simplificação local. |
| `strenc` | String encryption | Criptografa strings literais. É **global no arquivo**: basta aparecer em uma função para criptografar as strings do arquivo inteiro. |
| `fmerge` | Function merging | Junta funções anotadas com o mesmo `group=` em uma super-função. |
| `adec` | Anti-decompiler | Trampolins `indirectbr`, lixo em assembly e aliasing de ponteiros. |
| `shield` | Anti-optimization shield | Barreiras voláteis e identidades opacas para impedir que o otimizador desfaça a ofuscação. |
| `vm` | Code virtualization | Compila o corpo da função para um bytecode privado executado por uma VM. |
| `indbr` 🆕 | Indirect branch | Troca `br` diretos por `indirectbr` via tabela criptografada de `blockaddress`. Seguro com `-fPIC`. |
| `icall` 🆕 | Indirect call | Troca chamadas diretas por chamadas indiretas via tabela criptografada de ponteiros de função. Seguro com `-fPIC`. |
| `indgv` 🆕 | Indirect global | Troca usos diretos de variáveis globais por cargas de uma tabela criptografada de endereços. Seguro com `-fPIC`. |

Os passes indiretos aceitam `prob`, `maxSites`, `level` (0–3) e `scope=function|module`. Detalhes em [`docs/INDIRECT.md`](docs/INDIRECT.md).

### Parâmetros do `strenc`

| Parâmetro | Padrão | Valores | O que faz |
|---|---|---|---|
| `minlen` / `minlength` / `min` | 4 | 1–100 | Tamanho mínimo da string para ser criptografada (**não use `0`**: o valor é rejeitado e o `strenc` é desativado no arquivo). |
| `cipher` | `chacha` | `chacha`, `aes`, `xor` | Cifra usada. |
| `aes` | — | 0/1 | Atalho: `aes=1` seleciona AES, `aes=0` seleciona o XOR legado. `cipher=` tem prioridade. |
| `keysplit` | 1 | 0/1 | Divide o key schedule do AES entre segmento de dados e de código. |
| `skipfmt` / `skipformat` | 1 | 0/1, true/false, on/off, yes/no | Por padrão, strings que contêm `%` (strings de formato estilo `printf`, como `"[%s:%d] ..."`, `"%s/%s"`) **não** são criptografadas. Com `skipfmt=0` elas também são criptografadas. |
| `encfmt` / `encryptformat` | 0 | 0/1, true/false, on/off, yes/no | Apelido inverso de `skipfmt`: `encfmt=1` equivale a `skipfmt=0`. |

Exemplo (criptografa também as strings de formato):

```cmake
"SHELL:-mllvm -obf-default=strenc(minlen=1,cipher=chacha,skipfmt=0),indbr(level=2),icall(level=2),indgv(level=2)"
```

Como o `strenc` é global no arquivo, basta uma função usar `strenc(skipfmt=0)` (ou `strenc(encfmt=1)`) para as strings com `%` serem criptografadas no arquivo inteiro.

> **Conflitos:** `vm` não pode ser combinado com `flattening` nem com `indbr` na mesma função. Use um ou outro.

---

## Como ativar a ofuscação

### 1. Por função — `annotate("obf: ...")`

```cpp
#include <jni.h>

#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("mba, bcf, split")
int leve(int x) { return x * 3 + 7; }

OBF("mba(prob=70), flattening, indbr, icall, indgv, strenc")
extern "C" JNIEXPORT jint JNICALL
Java_com_exemplo_Native_calcular(JNIEnv*, jobject, jint a, jint b) {
    return a * b + 42;
}
```

Em C++ também vale `[[clang::annotate("obf: mba, bcf")]]`.

### 2. Por arquivo / trecho — `#pragma clang attribute`

```cpp
#include <jni.h>
#include <string>

// Coloque SEMPRE depois dos #include, para não ofuscar funções inline da STL/JNI
#pragma clang attribute push (__attribute__((annotate("obf: mba, bcf, flattening, strenc"))), apply_to = function)

int soma(int a, int b) { return a + b; }
const char* segredo() { return "minha_chave_secreta"; }

#pragma clang attribute pop
```

### 3. Global por linha de comando — `-obf-default`

Aplica a especificação a **todas as funções elegíveis** de cada arquivo compilado, sem anotar nada:

```cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=mba,bcf,indbr,icall,indgv,strenc"
)
```

Na linha de comando seria:

```bash
clang++ -O2 -mllvm -enable-obfuscation -mllvm -obf-default="mba,bcf,indbr,icall,indgv,strenc" arquivo.cpp
```

Comportamento:

- Recebem o padrão todas as funções definidas, exceto declarações, intrinsics, inicializadores gerados pelo compilador (`__cxx_global*`, `_GLOBAL__*`), funções auxiliares do ofuscador (`__obf_*`, `__strenc*`, `__vm_*`, `adec.*`) e funções `naked`.
- Se uma função também tiver `annotate("obf: ...")`, a anotação é **mesclada** por cima do padrão (os parâmetros da anotação vencem).
- Passes de módulo, como `strenc`, rodam mesmo sem nenhuma anotação no arquivo.

**Opt-out de uma função** — `noobf` ou `obf: none`:

```cpp
__attribute__((annotate("noobf")))
int nao_ofuscar(int x) { return x + 1; }

__attribute__((annotate("obf: none")))
int tambem_sem_ofuscacao(int x) { return x - 1; }
```

**Filtro por nome** — `-mllvm -obf-exclude="..."`: lista separada por vírgulas de trechos do nome de ligação (linkage name). Funções que casarem **não** recebem o `-obf-default` (anotações `obf:` explícitas continuam valendo).

```cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -obf-exclude=Java_,JNI_"
)
```

> Em C++, o filtro compara com o nome **mangled** (ex.: `_Z...`), não com o nome desmangled. Para excluir uma função C++ pelo nome simples, declare-a como `extern "C"`.

Mais opções globais (`-obf-seed`, `-obf-verbose`, limites de tamanho, relatórios) em [`docs/USER.md`](docs/USER.md).

---

## Compilar novas versões pelo GitHub Actions

O workflow [`.github/workflows/build-llvm21-win-ndk.yml`](.github/workflows/build-llvm21-win-ndk.yml) compila o toolchain Windows (runner `windows-2022`) com:

- LLVM `llvmorg-21.1.8` + este repositório como extensão estática (`LLVM_OBFUSCATOR_LINK_INTO_TOOLS=ON`);
- `-DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-w64-windows-gnu`;
- verificação de `Target: x86_64-w64-windows-gnu` e smoke test de ofuscação;
- artefato `xollvm-windows-llvm21-ndk-gnu-triple` (`.7z` com `bin/` e `lib/clang/21`).

Passos:

1. Abra **Actions** → **Build LLVM 21 Windows NDK (GNU default triple)** → **Run workflow** (branch `main`).
2. Ao terminar, baixe o artefato e extraia o `.7z` interno.
3. Copie `bin/{clang,clang++,clang-cl,opt}.exe` para `android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin/` de uma cópia do NDK r30 para Windows.
4. Gere os pacotes:

```powershell
7z a -t7z -mx=7 xollvm-ndk-r30-llvm21-windows-full.7z android-ndk-r30
7z a -t7z -mx=7 xollvm-r30-windows-bin-update.7z toolchains
```

Para compilar localmente, veja [`docs/BUILD.md`](docs/BUILD.md).

---

## Verificação da build

Build usado nesta versão: commit `f8b512e9` (merge do PR #2), workflow run `50370296710`, resultado **success**.

```
clang version 21.1.8
Target: x86_64-w64-windows-gnu
clang.exe MD5: 732644D5FCF5E9878C2E0DDD58ED80D0
```

| Arquivo | MD5 | SHA-256 |
|---|---|---|
| `clang.exe`, `clang++.exe`, `clang-cl.exe` | `732644d5fcf5e9878c2e0ddd58ed80d0` | `6c72414456a55bd469a792f6f6da27a9eae9d33de64e746d877b246b8481a223` |
| `opt.exe` | `6ce463677487fdb52cadc07de21cbc98` | `329ad07bedd8f5a0cb1f4e5804502e6e9a3e7cd36c81cb0e0ac5526aaffbdb00` |

---

---

## Perfis de compilação e seleção inteligente

O repositório inclui perfis prontos em `profiles/compilation-profiles.json`:

- `fast`: menor custo;
- `balanced`: equilíbrio recomendado;
- `hardened`: maior intensidade em funções selecionadas;
- `vm-diverse`: diversificação da VM para poucas funções críticas.

Para gerar métricas de uma unidade de tradução:

```bash
clang++ -O1 -emit-llvm -S src.cpp -o build/src.ll
opt -passes=obf-metrics -disable-output build/src.ll > build/src.metrics.jsonl
python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl
```

O seletor gera argumentos para `-obf-default` e `-obf-include`. O segundo aplica o perfil somente aos nomes de ligação exatos escolhidos pelas métricas. No Windows PowerShell, acrescente `--format powershell` para gerar o array de argumentos.

Guia completo: [Perfis de compilação e seleção inteligente](docs/PERFIS.md).

**Nota sobre particionamento:** o pass atual `split` divide blocos básicos dentro de uma função. Ele não realiza outlining em funções auxiliares. O particionamento real de funções permanece como desenvolvimento separado.

## Licença

Apache-2.0 WITH LLVM-exception. Veja [`LICENSE`](LICENSE).
