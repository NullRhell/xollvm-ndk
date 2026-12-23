# xOLLVM Build 0.6 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains, plugins e o pacote completo do Android NDK r30 para Windows, compilados a partir da branch `Archaic` no commit apontado pela tag `v0.6.0`. É uma atualização sobre a Build 0.5, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

## Novidades desta versão

### `stackobf`

O passe `stackobf` espalha o frame da função e, quando `sp_perturb=1`, altera o SP de forma dinâmica. Allocas elegíveis deixam de ficar num bloco contíguo previsível. O passe combina com `indbr`, `flattening` e o restante da pipeline.

### `indbr` e `flattening` com estado runtime encadeado

Em `indbr(level=3)` / `indbr(stateful=1)` e em `flattening(mba_state=1)`, cada salto passa a depender de um estado runtime `s` de 64 bits.

- O valor inicial `s_0` é reconstruído no construtor `.init_array` a partir de palavras-share em `.data` legível (`.obf.indbr.sh.*` / `.obf.fla.sh.*`). O imediato cru de `EntryExpected` não aparece no construtor, em `.rodata` nem em `.data`.
- A reconstrução usa loads voláteis, XOR das shares e um delta invariante a ASLR entre âncoras do próprio array de shares. Não há leitura de bytes de `.text`, portanto o caminho permanece seguro em AArch64 com Execute-Only Memory (XOM) no Android 10+.
- O construtor grava `P(EntryExpected)` em `.obf.indbr.s.*` / `.obf.fla.s.*`. A função inverte o polinômio de permutação nos loads voláteis e mistura zeros opacos vivos em `emitOpaqueInitialState`.
- As chaves de bloco `K_B` e os fixups de aresta `fix[edge]` deixam de ser `ConstantInt` crus. Cada valor sai de uma tabela privada `.obf.indbr.k.*` / `.obf.fla.k.*` com duas shares, pin volátil no seed runtime e mistura MBA. O `-O2` não reduz isso a um único imediato.

O salt, as shares e a máscara são ofuscação, não criptografia.

### MBA com polinômio de permutação não linear

`mba(poly=1)` e o estado encadeado de `indbr`/`flattening` usam um polinômio quadrático invertível módulo `2^w`, combinado com mul/XOR/rotate. A forma permanece não linear depois do `-O2` e é deliberadamente cara para um solver SMT como o Z3.

### Correções de vazamento JNI/Unity e predicados opacos

- `outline` marca helpers extraídos como `obf-extracted`, para que `g_unityHandle` / `dlclose` em `UnloadUnityLibrary` continuem ofuscáveis.
- `structaccess` esconde o GEP de byte `+0x30` típico de `GetEnv` em vtables JNI.
- Construtores `.init_array` de `indbr`/`flattening` deixam de plantar o seed esperado como store constante.
- `bcf` e os predicados opacos ganham famílias diversificadas, reduzindo assinaturas estáveis no disassembly.

Essas transformações mudam a representação de branches, chamadas, strings, frames e dados. Elas não removem os símbolos de destino do binário e não constituem criptografia.

## Pacote completo do Android NDK r30 para Windows

O asset `xollvm-android-ndk-r30-windows-x86_64-v0.6.0.7z` é o Android NDK r30 oficial para Windows (`Pkg.Revision = 30.0.16248370`) com o toolchain xOLLVM LLVM 21.1.8 sobreposto em `toolchains/llvm/prebuilt/windows-x86_64/`:

- `clang.exe`, `clang++.exe`, `opt.exe` e `llvm-objcopy.exe` vêm do build xOLLVM com triple padrão `x86_64-w64-windows-gnu`.
- Os headers de recurso em `lib/clang/21/include/` vêm do mesmo build.
- `source.properties`, `build/cmake/android.toolchain.cmake`, sysroot, `ld.lld.exe`, `llvm-ar.exe`, `llvm-strip.exe` e as bibliotecas Android em `lib/clang/21/lib/linux/` são preservados do NDK oficial.

O pacote pode ser apontado diretamente no Android Studio.

### `build.gradle` / `build.gradle.kts`

```gradle
android {
    ndkPath = "C:/Android/xollvm-android-ndk-r30"
    ndkVersion = "30.0.16248370"
}
```

### `local.properties`

```properties
ndk.dir=C:/Android/xollvm-android-ndk-r30
```

Extraia o `.7z` e use o diretório `android-ndk-r30` resultante. Ajuste o caminho para a pasta local. Mantenha uma cópia do NDK oficial para rollback.

O artefato `xollvm-windows-llvm21-ndk-gnu-triple-Release.7z` continua disponível para quem preferir sobrepor só o toolchain GNU-triple num NDK r30 já instalado.

Os plugins carregáveis `Obfuscator.so` (Linux x86_64) e `Obfuscator.dylib` (macOS ARM64) acompanham a release para quem usa `opt -load-pass-plugin=` / `clang -fpass-plugin=` fora do NDK integrado.

## Pacotes

A matriz de toolchains gera:

- **Windows x64** — LLVM/Clang com xOLLVM integrado.
- **Linux x86_64** — LLVM/Clang com xOLLVM integrado.
- **Linux ARM64** — LLVM/Clang com xOLLVM integrado.
- **macOS ARM64** — LLVM/Clang com xOLLVM integrado.
- **Windows / Android NDK r30** — toolchain Windows com triple padrão `x86_64-w64-windows-gnu`.
- **Android NDK r30 completo para Windows** — `xollvm-android-ndk-r30-windows-x86_64-v0.6.0.7z`, pronto para Android Studio.
- **Plugins carregáveis** — `Obfuscator.so` para Linux x86_64 e `Obfuscator.dylib` para macOS ARM64.

Os pacotes Linux desta release recebem nomes distintos por arquitetura (`linux-x86_64` e `linux-arm64`) para evitar colisões ao reunir os artefatos.

## Verificações do workflow

Os jobs compilam as toolchains e plugins e executam os smoke tests do workflow reutilizável: transformação por anotação, validação do IR com `opt -passes=verify` e teste do hook de compilação do Clang quando aplicável. O job Windows NDK verifica o triple padrão GNU e os marcadores atuais de `indbr`, `icall` e `indgv` em IR AArch64 Android. O job de empacotamento confere o NDK montado, o MD5 de `clang++.exe`, as runtime libs Android e um smoke test `aarch64-linux-android24`. Os smoke tests de empacotamento não equivalem à validação runtime completa de todas as combinações.

## Integridade

O asset `SHA256SUMS.txt` contém os hashes SHA-256 dos arquivos publicados. Verifique os pacotes antes de extrair ou instalar.

## Compatibilidade e limitações

- LLVM upstream: `llvmorg-21.1.8`.
- Android NDK de referência: r30 (`30.0.16248370`).
- O pacote Windows completo e o toolchain com triple GNU são os indicados para a integração Windows/Android Studio documentada.
- Os pacotes são toolchains host; não são bibliotecas Android já compiladas para cada ABI. Compile e valide separadamente `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64`.
- A release não afirma benchmarks nem validação runtime completa de todos os passes.

## Origem

- Branch: `Archaic`.
- Tag: `v0.6.0`.
- Workflow: [Build • v0.6 • LLVM 21 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/24-build-v0.6.yml).
- NDK oficial usado no empacotamento: `https://dl.google.com/android/repository/android-ndk-r30-windows.zip`.
