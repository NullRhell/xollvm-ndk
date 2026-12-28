# xOLLVM no Termux (Android ARM64)

Este guia cobre o pacote **xollvm-ndk** para Termux em `aarch64`: um Android NDK r30 cujo host é `aarch64-linux-android24` (API 24+), com os passes de obfuscação da branch `Archaic` ligados em `clang`/`opt`.

O script [`scripts/build-termux.sh`](../scripts/build-termux.sh) continua disponível para gerar só o plugin `Obfuscator.so` contra o LLVM já instalado no Termux. O pacote abaixo é o NDK completo para `ndk-build` e CMake.

## 1. Gerar o pacote no GitHub Actions

1. Abra [Build • Termux NDK • aarch64](https://github.com/NullRhell/xollvm-ndk/actions/workflows/build-termux.yml).
2. Use **Run workflow** na branch desejada (`Archaic` depois do merge).
3. Opcional: marque `publish_release` e informe `release_tag` para anexar o arquivo a uma GitHub Release.
4. Baixe o artefato `xollvm-ndk-termux-aarch64` (`xollvm-ndk-termux-aarch64.tar.xz` + `.sha256`).

O workflow:

- parte do mesmo LLVM `llvmorg-21.1.8` e do mesmo código xOLLVM da `Archaic` (passes `v0.7`, VM, `indbr`, `flattening`, `stackobf`, MBA não linear, etc.);
- gera `llvm-tblgen` / `clang-tblgen` nativos em x86_64;
- cruza `clang`, `lld` e os binutils LLVM pedidos para o host `aarch64-linux-android24` com o `android.toolchain.cmake` do NDK r30 (`ANDROID_ABI=arm64-v8a`, `ANDROID_STL=c++_static`);
- empacota `toolchains/llvm/prebuilt/linux-aarch64/` e ajusta `ndk-build` / CMake para `uname -m` = `aarch64`.

A primeira execução fria pode se aproximar do limite de 6 horas do GitHub Actions. `ccache` reduz as seguintes.

## 2. Instalar no Termux

Requisitos: Android ARM64, API 24 ou superior, Termux com armazenamento suficiente para o NDK extraído.

```bash
pkg update
pkg install tar xz-utils coreutils make python

# Confira o hash publicado junto do artefato.
sha256sum -c xollvm-ndk-termux-aarch64.tar.xz.sha256

tar -xf xollvm-ndk-termux-aarch64.tar.xz
export ANDROID_NDK_HOME="$PWD/android-ndk-r30"
export ANDROID_NDK_ROOT="$ANDROID_NDK_HOME"
export PATH="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-aarch64/bin:$PATH"
```

`uname -m` no Termux deve imprimir `aarch64`. O NDK empacotado usa o host tag `linux-aarch64`.

## 3. Smoke test — clang++ com flags xOLLVM

```bash
cat > termux-obf.cpp <<'EOF'
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("mba,bcf,substitution,indbr,stackobf")
int calcular(int valor) {
    int resultado = valor * 3 + 7;
    for (int i = 0; i < valor; ++i)
        resultado += (i ^ resultado);
    return resultado;
}

int main() { return calcular(4) == 0; }
EOF

clang++ --version
clang++ --target=aarch64-linux-android24 -O2 \
  -mllvm -enable-obfuscation \
  termux-obf.cpp -o termux-obf
./termux-obf; echo "exit=$?"

# Wrapper NDK (API 24), o mesmo nome usado pelo ndk-build:
aarch64-linux-android24-clang++ --version
armv7a-linux-androideabi24-clang++ --version
```

`opt -passes=obfuscation` também está no `PATH` depois do `export` acima, para inspecionar IR.

## 4. Smoke test — ndk-build

```bash
pkg install make
mkdir -p "$HOME/termux-ndk-smoke/jni"
cd "$HOME/termux-ndk-smoke"

cat > jni/Android.mk <<'EOF'
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := termux_smoke
LOCAL_SRC_FILES := smoke.c
LOCAL_CFLAGS := -mllvm -enable-obfuscation -mllvm -obf-default=mba,bcf,split
include $(BUILD_SHARED_LIBRARY)
EOF

cat > jni/Application.mk <<'EOF'
APP_ABI := arm64-v8a
APP_PLATFORM := android-24
APP_STL := c++_static
EOF

cat > jni/smoke.c <<'EOF'
int termux_smoke(int x) { return x + 1; }
EOF

"$ANDROID_NDK_HOME/ndk-build" NDK_LOG=1
ls -l libs/arm64-v8a/libtermux_smoke.so
```

Se `ndk-build` reclamar de `make`, instale `make` no Termux. O pacote não inclui o `make` x86_64 do NDK oficial.

## 5. CMake no Termux

```bash
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-24 \
  -DANDROID_STL=c++_static
cmake --build build
```

O `android.toolchain.cmake` deste pacote resolve `linux-aarch64` quando o processador do host é `aarch64`.

## 6. Limitações

- Os binários host são Bionic AArch64. Eles não rodam em Linux glibc x86_64.
- `ndk-gdb` / `ndk-stack` usam o `python3` do Termux (`pkg install python`); o Python x86_64 do NDK oficial foi removido.
- LLDB, RenderScript e `simpleperf` host x86_64 não fazem parte deste recorte. O compilador, o linker e os binutils LLVM listados no workflow são o conjunto suportado.
- Ofuscação continua sujeita às mesmas regras da `Archaic` (`vm` não combina com `flattening`/`indbr` na mesma função, etc.). Consulte o [Guia do usuário](USER.md).
- Um smoke test de compilação não substitui validação runtime no aplicativo de destino.
