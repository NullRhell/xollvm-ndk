# Compilação do xOLLVM

Este guia cobre a linha **LLVM 21.1.8** da branch `Archaic`, incluindo builds de host, integração com Android NDK r30 e execução no Termux.

## 1. Matriz de toolchains — Build 0.5

A Build 0.5 compila o commit de lançamento da branch `Archaic`, usando LLVM 21.1.8 e a configuração Windows/Android NDK r30. Além dos toolchains host e plugins, o workflow monta o Android NDK r30 completo para Windows, pronto para o Android Studio.

| Plataforma | Workflow | Artefato |
|---|---|---|
| Windows x64 | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Linux x86_64 | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Linux ARM64 | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| macOS ARM64 | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Windows / Android NDK r30 | [Build 0.5 — Windows NDK](../.github/workflows/11-build-windows-ndk-r30.yml) | Toolchain Windows com triple padrão GNU |
| Android NDK r30 completo (Windows) | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | `xollvm-android-ndk-r30-windows-x86_64-v0.5.0.7z` |
| Plugins carregáveis | [Build 0.5](../.github/workflows/23-build-v0.5.yml) | Linux x86_64 e macOS ARM64 |

### Release v0.5.0

A release é publicada quando o commit enviado à branch `Archaic` contém `[release-0.5]` e todos os jobs de toolchain, NDK e empacotamento terminam com sucesso. Ela reúne os pacotes, plugins, o NDK completo e `SHA256SUMS.txt`. As builds 0.2/0.3/0.4 e as releases `v0.2.0`/`v0.3.0`/`v0.4.0` permanecem preservadas.

No Android Studio, extraia o `.7z` e aponte `android { ndkPath = "..." }` ou `ndk.dir` em `local.properties` para a pasta `android-ndk-r30`. Consulte `.github/RELEASE_NOTES_v0.5.md`.

## Matriz anterior — Build 0.2

| Plataforma | Workflow | Artefato |
|---|---|---|
| Windows x64 | [Build 0.2](../.github/workflows/20-build-v0.2.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Linux x86_64 | [Build 0.2](../.github/workflows/20-build-v0.2.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Linux ARM64 | [Build 0.2](../.github/workflows/20-build-v0.2.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| macOS ARM64 | [Build 0.2](../.github/workflows/20-build-v0.2.yml) | Clang + opt + llvm-objcopy com xOLLVM integrado |
| Windows / Android NDK r30 | [Build 0.2 — Windows NDK](../.github/workflows/11-build-windows-ndk-r30.yml) | Toolchain Windows com triple padrão GNU |
| Termux / Android ARM64 | [Build Termux NDK](../.github/workflows/build-termux.yml) | NDK r30 host `linux-aarch64` (`xollvm-ndk-termux-aarch64.tar.xz`) |
| Termux / plugin local | [Script local](../scripts/build-termux.sh) | Build para o LLVM instalado no Termux; não é um NDK completo |

O workflow Build 0.2 aceita pull request para `Archaic` e execução manual. O job reutilizável do Windows NDK r30 é chamado pelo workflow principal, portanto seus artefatos entram na mesma execução e na release. Ele também pode ser executado isoladamente.

## 2. Baixar os artefatos da Build 0.2

1. Abra [GitHub Actions](https://github.com/YanRhell/xollvm-ndk/actions/workflows/20-build-v0.2.yml).
2. Escolha uma execução concluída.
3. Abra o job da plataforma desejada e baixe o artefato correspondente.
4. Extraia o pacote e confira os executáveis em `bin/`: `clang`, `opt` e `llvm-objcopy`.

Para Android Studio no Windows, baixe também o artefato `xollvm-windows-llvm21-ndk-gnu-triple`. Mantenha uma cópia original do NDK para rollback.

### Release v0.2.0

Quando todos os jobs terminam com sucesso, um push para `Archaic` cujo commit message contém `[release]` publica `v0.2.0`. A release reúne os pacotes Windows/Linux/macOS, os plugins carregáveis, o pacote Windows NDK r30 e `SHA256SUMS.txt`. A publicação é automática e pública; não use o marcador em commits comuns.

## 3. Compilar o plugin carregável no Linux

No Ubuntu 24.04:

```bash
sudo apt-get update
sudo apt-get install -y wget cmake ninja-build python3
wget -qO llvm.sh https://apt.llvm.org/llvm.sh
chmod +x llvm.sh
sudo ./llvm.sh 21
sudo apt-get install -y llvm-21-dev clang-21 llvm-21-tools
llvm-config-21 --version
```

Confirme LLVM 21.1.8. Na raiz do repositório:

```bash
cmake -S . -B build -G Ninja \
  -DLLVM_DIR="$(llvm-config-21 --cmakedir)" \
  -DCMAKE_C_COMPILER=clang-21 \
  -DCMAKE_CXX_COMPILER=clang++-21 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build --target Obfuscator --parallel 2
```

O resultado esperado é `build/Obfuscator.so`. Carregue o plugin somente com ferramentas LLVM da mesma versão e arquitetura.

## 4. Smoke test do plugin

```bash
cat > sample.c <<'EOF'
__attribute__((annotate("obf: constenc(prob=50),substitution(loop=1)")))
int calculate(int x) {
    int result = 0;
    for (int i = 0; i < x; ++i)
        result += (i * 3) ^ 7;
    return result;
}
EOF
clang-21 -O0 -emit-llvm -S sample.c -o sample.ll
opt-21 -load-pass-plugin=./build/Obfuscator.so \
  -passes=obfuscation -obf-verify -S sample.ll -o sample.obf.ll
opt-21 -passes=verify sample.obf.ll -disable-output
```

## 5. Binary Watermarking

Depois de compilar e linkar o executável ou biblioteca:

```bash
python3 utils/binary_watermark.py embed build/libapp.so \
  --id "com.exemplo.app:1.0.0:build-42" \
  --project "MeuAplicativo" --version "1.0.0"
python3 utils/binary_watermark.py verify build/libapp.so
```

No Windows, informe o caminho do executável `llvm-objcopy.exe` com `--objcopy`. Faça isso depois do link e antes de assinar/empacotar. Consulte [Binary Watermarking](BINARY_WATERMARKING.md).

## 6. Termux (Android ARM64)

O Termux usa Android/Bionic. Um plugin Linux/glibc não substitui um plugin nativo para Termux.

Há dois fluxos:

1. **NDK completo para o host Termux** — workflow [Build • Termux NDK • aarch64](../.github/workflows/build-termux.yml). Ele cruza LLVM 21.1.8 + xOLLVM para `aarch64-linux-android24` e publica `xollvm-ndk-termux-aarch64.tar.xz` com `toolchains/llvm/prebuilt/linux-aarch64/`. Instalação, `PATH` e smoke tests (`clang++` e `ndk-build`) estão em [TERMUX.md](TERMUX.md).
2. **Plugin local** contra o LLVM já instalado no aparelho:

```bash
pkg update
pkg install clang llvm cmake ninja python git
git clone https://github.com/YanRhell/xollvm-ndk.git
cd xollvm-ndk
bash scripts/build-termux.sh
```

O plugin fica em `dist/termux-aarch64/`. Esse segundo fluxo serve para testar IR no LLVM do Termux; o NDK cruzado do item 1 é o pacote para `ndk-build`/CMake no aparelho.

## 7. Problemas comuns

| Sintoma | Verificação |
|---|---|
| Plugin não carrega | Versão, arquitetura e caminho de LLVM/Clang/opt. |
| `aes_stub_bc.inc` ausente | Reconfigure CMake e confira o alvo `aes_stub_inc`. |
| CMake não encaminha `-mllvm` | Use um item `SHELL:-mllvm <opção>` por flag. |
| `fpart` não cria helper | Confira elegibilidade, limites e exclusões no guia de Function Partitioning. |
| `llvm-objcopy` não encontrado | Passe o caminho completo em `--objcopy`. |
| Watermark já existe | A ferramenta recusa duplicar a seção `.xollvm`; verifique o binário antes de tentar novamente. |
| Build Windows consome muita RAM | Use o workflow oficial e não aumente o paralelismo de link sem medir a memória. |

## 8. Evidências de validação

Registre commit SHA, versão LLVM, sistema, arquitetura, workflow/run, target/ABI e resultado. Diferencie compilação do toolchain, compilação do plugin, verificação de IR, runtime, watermark e benchmark. Um build host não valida automaticamente as ABIs Android.
