#!/data/data/com.termux/files/usr/bin/bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-termux}"
DIST_DIR="${DIST_DIR:-$ROOT/dist/termux-aarch64}"

die() { printf 'ERROR: %s\\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "Comando ausente: $1. Instale os pacotes do Termux indicados em docs/BUILD.md."; }

need clang
need clang++
need opt
need llvm-config
need cmake
need ninja
need python

LLVM_VERSION="$(llvm-config --version)"
case "$LLVM_VERSION" in
  21.1.8) ;;
  *) die "Este build foi preparado para LLVM 21.1.8; encontrado: $LLVM_VERSION. Não misture plugin e opt de versões diferentes." ;;
esac

LLVM_DIR="$(llvm-config --cmakedir)"
[ -f "$LLVM_DIR/LLVMConfig.cmake" ] || die "LLVMConfig.cmake não encontrado em: $LLVM_DIR"

printf '%s\\n' "== xOLLVM Termux ARM64 ==" "LLVM: $LLVM_VERSION" "LLVM_DIR: $LLVM_DIR" "Prefixo: ${PREFIX:-desconhecido}"
clang --version | head -n 1
opt --version | head -n 1

cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \\
  -DCMAKE_BUILD_TYPE=Release \\
  -DCMAKE_C_COMPILER="$(command -v clang)" \\
  -DCMAKE_CXX_COMPILER="$(command -v clang++)" \\
  -DLLVM_DIR="$LLVM_DIR" \\
  -DCMAKE_INSTALL_PREFIX="${PREFIX:-$ROOT/install-termux}"

cmake --build "$BUILD_DIR" --parallel "${JOBS:-2}" --target Obfuscator

PLUGIN="$BUILD_DIR/Obfuscator.so"
[ -f "$PLUGIN" ] || die "O plugin não foi gerado em $PLUGIN"

mkdir -p "$DIST_DIR"
install -m 755 "$PLUGIN" "$DIST_DIR/Obfuscator.so"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/smoke.c" <<'EOF'
#define OBF(spec) __attribute__((annotate("obf: " spec)))
OBF("mba, bcf, split")
int termux_smoke(int x) {
    int value = x * 3 + 7;
    for (int i = 0; i < x; ++i) value += (i ^ value);
    return value;
}
EOF

clang -O0 -emit-llvm -S "$TMP/smoke.c" -o "$TMP/smoke.ll"
opt -load-pass-plugin="$DIST_DIR/Obfuscator.so" \\
  -passes=obfuscation "$TMP/smoke.ll" -S -o "$TMP/smoke-obf.ll"
opt -passes=verify "$TMP/smoke-obf.ll" -disable-output

printf '\\n%s\\n' "Build e smoke test concluídos." "Plugin: $DIST_DIR/Obfuscator.so" "Arquitetura esperada: aarch64 / Android Bionic"
