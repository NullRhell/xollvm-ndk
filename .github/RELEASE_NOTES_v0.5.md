# xOLLVM Build 0.5 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains, plugins e o pacote completo do Android NDK r30 para Windows, compilados a partir da branch `Archaic` no commit apontado pela tag `v0.5.0`. É uma atualização sobre a Build 0.4, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

## Novidades desta versão

### `indbr` endurecido para ELF 64-bit

Em alvos ELF de 64 bits compilados com `-fPIC -ffunction-sections`, o `indbr` deixa de materializar o destino do branch no corpo da função.

- Cada função recebe uma tabela embaralhada `.obf.indbr.t.*` com offsets relativos intra-função, salt por slot e máscara aplicada no construtor `.init_array`.
- O corpo da função lê a tabela com loads voláteis, decodifica o offset, soma a âncora da própria função e salta com `indirectbr` / `BR`.
- Referências literais `sub_...` (`ADRP+ADD` / `R_AARCH64_RELATIVE`) somem do corpo da função no IDA/Ghidra. O IDA deixa de mostrar o endereço do bloco-alvo imediatamente antes de `BR X8`.
- A âncora runtime continua sendo a própria função; os destinos reais ficam só na tabela de offsets, não como `blockaddress` no código.

O salt e a máscara são ofuscação, não criptografia. Loops continuam ignorados por padrão (`loops=include` é opt-in). `scope=module` permanece rejeitado.

### Novos passes

- **`outline`** (`func-outline`, `funcoutline`) — extrai blocos básicos elegíveis para helpers `internal noinline` `.obf.out.<hex>` (`prob`, `min_insts`, `max_outlines`).
- **`bogusfuncs`** (`bogus-funcs`) — gera decoys `.obf.aux.<hex>` ancorados por um ramo opaco falso em runtime (`count`, `prob`).
- **`cmpobf`** (`cmp-obf`) — ofusca comparações inteiras elegíveis.
- **`rodatasplit`** + **`varsplit`** (`dataobf`) — fatia tabelas `.rodata` e divide variáveis locais `i32`/`i64`.
- **`strenc(mode=stack, zeroize=1)`** — decifra strings em alloca local e zera o buffer com stores `volatile`, incluindo a chave ChaCha e o caminho de unwind.
- **`flattening` endurecido** — `level=1..3`, `dispatchers=1..4` e `mba_state=0|1` para CFF multi-dispatcher com atualização MBA do estado.

### Correção do crash `noinline` + `alwaysinline`

O `vcall` e todos os passes que geram thunks/helpers deixam de combinar `noinline` com `alwaysinline` no mesmo helper. Essa combinação abortava o Clang em funções com despacho virtual e em wrappers gerados pelos demais passes.

### Correções da auditoria

- Vazamento de `.rodata` em `-O2` no `rodatasplit`.
- Suporte a `isnan()` / `llvm.is.fpclass` na VM com Clang 21.
- `bindAntiDebug` no Linux via `TracerPid`.
- `mba.noise` passa a respeitar flags desligadas.
- Validador do `watermark`.
- IDs únicos no `flattening`.

Essas transformações mudam a representação de branches, chamadas, strings e dados. Elas não removem os símbolos de destino do binário e não constituem criptografia.

## Pacote completo do Android NDK r30 para Windows

O asset `xollvm-android-ndk-r30-windows-x86_64-v0.5.0.7z` é o Android NDK r30 oficial para Windows (`Pkg.Revision = 30.0.16248370`) com o toolchain xOLLVM LLVM 21.1.8 sobreposto em `toolchains/llvm/prebuilt/windows-x86_64/`:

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
- **Android NDK r30 completo para Windows** — `xollvm-android-ndk-r30-windows-x86_64-v0.5.0.7z`, pronto para Android Studio.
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
- Tag: `v0.5.0`.
- Workflow: [Build • v0.5 • LLVM 21 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/23-build-v0.5.yml).
- NDK oficial usado no empacotamento: `https://dl.google.com/android/repository/android-ndk-r30-windows.zip`.
