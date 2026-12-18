## xOLLVM (LLVM 21.1.8) para Android NDK r30 — Windows

Primeira versão publicada neste repositório privado. Toolchain **Windows x64** com o ofuscador xOLLVM embutido, pronto para substituir o `clang` do **Android NDK r30** no **Android Studio**.

### O que está incluído
- **`indbr`** (indirect branch), **`icall`** (indirect call) e **`indgv`** (indirect global) — compatíveis com `-fPIC` no Android ARM64, sem relocations de texto.
- **`-mllvm -obf-default="<passes>"`** — aplica a ofuscação globalmente em todas as funções do arquivo, sem precisar anotar uma por uma.
- **`noobf` / `obf: none`** — opt-out por função.
- **`-mllvm -obf-exclude="<trechos>"`** — filtro por nome para o `-obf-default`.
- **Target padrão `x86_64-w64-windows-gnu`**, igual ao clang original do NDK r30 para Windows — sem os erros de `/TP` no Android Studio.

### Arquivos
| Arquivo | Conteúdo |
|---|---|
| `xollvm-ndk-r30-llvm21-windows-full.7z` | NDK r30 completo para Windows já com o xOLLVM (raiz `android-ndk-r30/`) |
| `xollvm-r30-windows-bin-update.7z` | Atualização rápida: só `toolchains/llvm/prebuilt/windows-x86_64/bin/{clang,clang++,clang-cl,opt}.exe` |
| `SHA256SUMS.txt` | Somas SHA-256 dos dois `.7z` |

### Build
- Commit de origem: `f8b512e9` (merge do PR #2)
- Workflow: `build-llvm21-win-ndk.yml`, run `50370296710` — **success**
- `clang.exe --version` → `Target: x86_64-w64-windows-gnu`
- MD5 do `clang.exe`: `732644D5FCF5E9878C2E0DDD58ED80D0`

Instruções de instalação e uso no [README](../blob/main/README.md).
