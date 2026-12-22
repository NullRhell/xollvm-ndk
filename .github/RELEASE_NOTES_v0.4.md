# xOLLVM Build 0.4 — LLVM 21.1.8 / Android NDK r30

Esta release reúne os toolchains, plugins e o pacote completo do Android NDK r30 para Windows, compilados a partir da branch `Archaic` no commit apontado pela tag `v0.4.0`. É uma atualização sobre a Build 0.3, mantendo LLVM 21.1.8 e Android NDK r30 como referências.

## Novidades desta versão

### Passes indiretos endurecidos

- **`icall`** — as chamadas diretas elegíveis passam por uma tabela embaralhada de entradas `i64`, com decoys, índice ofuscado e decode por callsite. `level=1` usa encoding relativo estático; `level=2` (padrão) e `level=3` preenchem a tabela no construtor `.init_array` e aplicam máscara de runtime. `scope=module` compartilha a tabela; `scope=function` isola por função. `external=include` materializa imports no construtor. O backend exige alvo ELF e ponteiros integrais de 64 bits.
- **`indgv`** — referências elegíveis a globais passam por tabela embaralhada com decoys, índice MBA e decode não-linear por site. O resolvedor legado por `switch` (`__obf_indgv_resolve`) foi removido. `level=2/3` preenchem a tabela no construtor `.init_array`. TLS, aliases, EH e usos especiais permanecem diretos.
- **`indbr`** — branches elegíveis viram `indirectbr` com células locais e máscara derivada em runtime. Loops são ignorados por padrão (`loops=include` é opt-in). `scope=module` continua rejeitado.

Essas transformações mudam a representação de chamadas, branches e acessos a dados. Elas não removem os símbolos de destino do binário e não constituem criptografia.

### Demais passes atualizados

- **`strenc`** — criptografia de strings elegíveis, com política `skipfmt`/`encfmt` para strings de formato.
- **`constenc`** — proteção de constantes inteiras elegíveis.
- **`vcall`** — despacho virtual com variação de índice e entradas decoy.
- **`aliasaccess`** — indireção por slot de ponteiro local para allocas elegíveis.

### Marca por função e stub de exportação

- **`watermark`** — planta um texto em claro no corpo da função anotada, visível no pseudocódigo e nas xrefs do IDA/Ghidra. Sem `text=`, usa `-obf-watermark`.
- **`stub` / `exportstub`** — move o corpo de funções exportadas (`JNI_OnLoad`, `Java_*` e demais símbolos com visibilidade default) para uma implementação interna oculta e deixa o export como trampolim. `-obf-export-stub` aplica `stub(exported=1)` automaticamente.

### Auditoria de flags

Parâmetros desconhecidos de `icall`, `indgv`, `indbr` e `stub` passam a ser rejeitados. `mode` e `cache` em `indbr`/`indgv` emitem aviso de deprecação e não selecionam backend. Os avisos de parâmetro desconhecido dos demais passes permanecem no parser de anotações.

## Pacote completo do Android NDK r30 para Windows

O asset `xollvm-android-ndk-r30-windows-x86_64-v0.4.0.7z` é o Android NDK r30 oficial para Windows (`Pkg.Revision = 30.0.16248370`) com o toolchain xOLLVM LLVM 21.1.8 sobreposto em `toolchains/llvm/prebuilt/windows-x86_64/`:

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

## Pacotes

A matriz de toolchains gera:

- **Windows x64** — LLVM/Clang com xOLLVM integrado.
- **Linux x86_64** — LLVM/Clang com xOLLVM integrado.
- **Linux ARM64** — LLVM/Clang com xOLLVM integrado.
- **macOS ARM64** — LLVM/Clang com xOLLVM integrado.
- **Windows / Android NDK r30** — toolchain Windows com triple padrão `x86_64-w64-windows-gnu`.
- **Android NDK r30 completo para Windows** — `xollvm-android-ndk-r30-windows-x86_64-v0.4.0.7z`, pronto para Android Studio.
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
- Tag: `v0.4.0`.
- Workflow: [Build • v0.4 • LLVM 21 / NDK r30](https://github.com/YanRhell/xollvm-ndk/actions/workflows/22-build-v0.4.yml).
- NDK oficial usado no empacotamento: `https://dl.google.com/android/repository/android-ndk-r30-windows.zip`.
