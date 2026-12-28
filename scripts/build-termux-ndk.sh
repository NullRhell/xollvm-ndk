#!/usr/bin/env bash
# Cross-compile xOLLVM (LLVM 21.1.8 + obfuscator linked into clang/opt) as an
# Android ARM64 host toolchain for Termux: aarch64-linux-android24.
#
# The GitHub Actions workflow .github/workflows/build-termux.yml is the
# supported entry point. This script can also run on an Ubuntu x86_64 host
# that already has the Android NDK r30, clang 21, cmake, ninja and ccache.
set -Eeuo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

LLVM_REF="${LLVM_REF:-llvmorg-21.1.8}"
LLVM_MAJOR="${LLVM_MAJOR:-21}"
ANDROID_API="${ANDROID_API:-24}"
ANDROID_ABI="${ANDROID_ABI:-arm64-v8a}"
HOST_TRIPLE="${HOST_TRIPLE:-aarch64-linux-android${ANDROID_API}}"
TARGETS_TO_BUILD="${LLVM_TARGETS_TO_BUILD:-AArch64;ARM;X86}"

WORK_DIR="${WORK_DIR:-$ROOT/out/termux-ndk}"
LLVM_SRC="${LLVM_SRC:-$WORK_DIR/llvm-src}"
XOLLVM_SRC="${XOLLVM_SRC:-$ROOT}"
NDK_ROOT="${NDK_ROOT:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
NATIVE_BUILD_DIR="${NATIVE_BUILD_DIR:-$WORK_DIR/build-native}"
CROSS_BUILD_DIR="${CROSS_BUILD_DIR:-$WORK_DIR/build-android-aarch64}"
INSTALL_DIR="${INSTALL_DIR:-$WORK_DIR/install-android-aarch64}"
NATIVE_TOOL_DIR="${NATIVE_TOOL_DIR:-$WORK_DIR/native-tools}"

JOBS="${JOBS:-$(nproc)}"
LINK_JOBS="${LLVM_PARALLEL_LINK_JOBS:-2}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "missing command: $1"; }
log() { printf '\n== %s ==\n' "$*"; }

need cmake
need ninja
need python3
need git
need ccache

[ -n "$NDK_ROOT" ] || die "set NDK_ROOT / ANDROID_NDK_HOME to the Android NDK r30 root"
[ -f "$NDK_ROOT/build/cmake/android.toolchain.cmake" ] || \
  die "android.toolchain.cmake not found under $NDK_ROOT"
[ -f "$NDK_ROOT/source.properties" ] || die "NDK source.properties missing: $NDK_ROOT"
grep -q 'Pkg.ReleaseName *= *r30' "$NDK_ROOT/source.properties" || \
  die "NDK at $NDK_ROOT is not r30"
grep -q '30.0.16248370' "$NDK_ROOT/source.properties" || \
  die "NDK revision is not 30.0.16248370"

AES_STUB_CLANG="${AES_STUB_CLANG:-}"
if [ -z "$AES_STUB_CLANG" ]; then
  if command -v "clang-${LLVM_MAJOR}" >/dev/null 2>&1; then
    AES_STUB_CLANG="$(command -v "clang-${LLVM_MAJOR}")"
  elif command -v clang >/dev/null 2>&1; then
    AES_STUB_CLANG="$(command -v clang)"
  else
    die "clang ${LLVM_MAJOR} is required to emit the AES stub bitcode"
  fi
fi
"$AES_STUB_CLANG" --version | grep -q "clang version ${LLVM_MAJOR}\\." || \
  die "AES stub compiler must be Clang ${LLVM_MAJOR}.x: $AES_STUB_CLANG"

mkdir -p "$WORK_DIR" "$NATIVE_TOOL_DIR"

if [ ! -d "$LLVM_SRC/llvm" ]; then
  log "Fetch stock LLVM ${LLVM_REF}"
  rm -rf "$LLVM_SRC"
  git clone --depth 1 --branch "$LLVM_REF" https://github.com/llvm/llvm-project "$LLVM_SRC"
fi
[ -f "$LLVM_SRC/llvm/CMakeLists.txt" ] || die "LLVM source missing: $LLVM_SRC"
[ -f "$XOLLVM_SRC/CMakeLists.txt" ] || die "xOLLVM source missing: $XOLLVM_SRC"
grep -q 'LLVM_OBFUSCATOR_LINK_INTO_TOOLS' "$XOLLVM_SRC/CMakeLists.txt" || \
  die "xOLLVM CMakeLists.txt is not the Archaic in-tree obfuscator"

# ---------------------------------------------------------------------------
# Native x86_64 tablegen / llvm-config. Cross builds cannot run target tblgen.
# ---------------------------------------------------------------------------
log "Configure native host tools"
cmake -S "$LLVM_SRC/llvm" -B "$NATIVE_BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_ENABLE_PROJECTS="clang;lld" \
  -DLLVM_ENABLE_RTTI=ON \
  -DLLVM_ENABLE_EH=ON \
  -DLLVM_TARGETS_TO_BUILD="$TARGETS_TO_BUILD" \
  -DLLVM_INCLUDE_TESTS=OFF \
  -DLLVM_BUILD_TESTS=OFF \
  -DLLVM_INCLUDE_BENCHMARKS=OFF \
  -DLLVM_BUILD_BENCHMARKS=OFF \
  -DLLVM_INCLUDE_DOCS=OFF \
  -DLLVM_INCLUDE_EXAMPLES=OFF \
  -DCLANG_INCLUDE_TESTS=OFF \
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
  -DCLANG_ENABLE_ARCMT=OFF \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DLLVM_ENABLE_ZLIB=OFF \
  -DLLVM_ENABLE_ZSTD=OFF \
  -DLLVM_ENABLE_LIBEDIT=OFF \
  -DLLVM_ENABLE_LIBXML2=OFF \
  -DLLVM_ENABLE_TERMINFO=OFF \
  -DLLVM_ENABLE_LIBPFM=OFF \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DLLVM_PARALLEL_LINK_JOBS="$LINK_JOBS"

log "Build native llvm-tblgen, clang-tblgen, llvm-config"
cmake --build "$NATIVE_BUILD_DIR" --parallel "$JOBS" --target \
  llvm-tblgen clang-tblgen llvm-config

for tool in llvm-tblgen clang-tblgen llvm-config; do
  [ -x "$NATIVE_BUILD_DIR/bin/$tool" ] || die "native tool missing: $tool"
  cp -f "$NATIVE_BUILD_DIR/bin/$tool" "$NATIVE_TOOL_DIR/$tool"
done
# lld tablegen is not a separate binary; llvm-tblgen covers lld.
file "$NATIVE_TOOL_DIR/llvm-tblgen"
"$NATIVE_TOOL_DIR/llvm-tblgen" --version | head -n 1 || true

# Drop native object files before the cross build so the runner keeps disk.
if [ "${KEEP_NATIVE_BUILD:-0}" != "1" ]; then
  log "Prune native build objects"
  find "$NATIVE_BUILD_DIR" -mindepth 1 -maxdepth 1 ! -name bin -exec rm -rf {} +
fi

# ---------------------------------------------------------------------------
# Cross-compile clang/lld/binutils for the Android ARM64 host.
# ---------------------------------------------------------------------------
log "Configure Android ARM64 cross build (${HOST_TRIPLE})"
cmake -S "$LLVM_SRC/llvm" -B "$CROSS_BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI="$ANDROID_ABI" \
  -DANDROID_PLATFORM="android-${ANDROID_API}" \
  -DANDROID_STL=c++_static \
  -DANDROID_ALLOW_UNDEFINED_SYMBOLS=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" \
  -DLLVM_HOST_TRIPLE="$HOST_TRIPLE" \
  -DLLVM_DEFAULT_TARGET_TRIPLE="$HOST_TRIPLE" \
  -DLLVM_TARGET_ARCH=AArch64 \
  -DLLVM_NATIVE_TOOL_DIR="$NATIVE_TOOL_DIR" \
  -DLLVM_TABLEGEN="$NATIVE_TOOL_DIR/llvm-tblgen" \
  -DCLANG_TABLEGEN="$NATIVE_TOOL_DIR/clang-tblgen" \
  -DLLVM_ENABLE_PROJECTS="clang;lld" \
  -DLLVM_ENABLE_RTTI=ON \
  -DLLVM_ENABLE_EH=ON \
  -DLLVM_TARGETS_TO_BUILD="$TARGETS_TO_BUILD" \
  -DLLVM_INCLUDE_TESTS=OFF \
  -DLLVM_BUILD_TESTS=OFF \
  -DLLVM_INCLUDE_BENCHMARKS=OFF \
  -DLLVM_BUILD_BENCHMARKS=OFF \
  -DLLVM_INCLUDE_DOCS=OFF \
  -DLLVM_INCLUDE_EXAMPLES=OFF \
  -DLLVM_INCLUDE_UTILS=ON \
  -DCLANG_INCLUDE_TESTS=OFF \
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
  -DCLANG_ENABLE_ARCMT=OFF \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DLLVM_ENABLE_BACKTRACES=OFF \
  -DLLVM_ENABLE_CRASH_OVERRIDES=OFF \
  -DLLVM_ENABLE_ZLIB=OFF \
  -DLLVM_ENABLE_ZSTD=OFF \
  -DLLVM_ENABLE_LIBEDIT=OFF \
  -DLLVM_ENABLE_LIBXML2=OFF \
  -DLLVM_ENABLE_TERMINFO=OFF \
  -DLLVM_ENABLE_LIBPFM=OFF \
  -DLLVM_ENABLE_BINDINGS=OFF \
  -DLLVM_ENABLE_FFI=OFF \
  -DLLVM_ENABLE_LIBCXX=OFF \
  -DLLVM_BUILD_LLVM_DYLIB=OFF \
  -DLLVM_LINK_LLVM_DYLIB=OFF \
  -DCLANG_LINK_CLANG_DYLIB=OFF \
  -DLLVM_BUILD_RUNTIME=OFF \
  -DLLVM_DISTRIBUTION_COMPONENTS="clang;clang-resource-headers;opt;lld;llvm-ar;llvm-strip;llvm-nm;llvm-objcopy;llvm-objdump;llvm-readobj;llvm-symbolizer" \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DLLVM_PARALLEL_LINK_JOBS="$LINK_JOBS" \
  -DLLVM_EXTERNAL_PROJECTS=Obfuscator \
  -DLLVM_EXTERNAL_OBFUSCATOR_SOURCE_DIR="$XOLLVM_SRC" \
  -DLLVM_OBFUSCATOR_LINK_INTO_TOOLS=ON \
  -D_AES_CLANG_EXE="$AES_STUB_CLANG" \
  -DAES_STUB_TARGET="$HOST_TRIPLE" \
  -DCMAKE_INSTALL_PREFIX="$INSTALL_DIR"

log "Build and install Android host distribution"
cmake --build "$CROSS_BUILD_DIR" --parallel "$JOBS" --target install-distribution

[ -x "$INSTALL_DIR/bin/clang" ] || die "cross clang was not installed"
[ -e "$INSTALL_DIR/bin/clang++" ] || ln -s clang "$INSTALL_DIR/bin/clang++"
[ -x "$INSTALL_DIR/bin/opt" ] || die "cross opt was not installed"
[ -x "$INSTALL_DIR/bin/lld" ] || die "cross lld was not installed"

if [ ! -e "$INSTALL_DIR/bin/ld.lld" ]; then
  ln -s lld "$INSTALL_DIR/bin/ld.lld"
fi
if [ ! -e "$INSTALL_DIR/bin/ld" ]; then
  ln -s ld.lld "$INSTALL_DIR/bin/ld"
fi

if [ ! -e "$INSTALL_DIR/bin/llvm-ranlib" ]; then
  ln -s llvm-ar "$INSTALL_DIR/bin/llvm-ranlib"
fi
if [ ! -e "$INSTALL_DIR/bin/llvm-strip" ] && [ -e "$INSTALL_DIR/bin/llvm-objcopy" ]; then
  ln -s llvm-objcopy "$INSTALL_DIR/bin/llvm-strip"
fi

for tool in llvm-ar llvm-ranlib llvm-strip llvm-nm llvm-objcopy llvm-objdump llvm-readobj llvm-symbolizer; do
  [ -e "$INSTALL_DIR/bin/$tool" ] || die "missing installed tool: $tool"
done

log "Installed Android host tools"
ls -lh "$INSTALL_DIR/bin"
printf 'INSTALL_DIR=%s\n' "$INSTALL_DIR"
printf 'NATIVE_TOOL_DIR=%s\n' "$NATIVE_TOOL_DIR"
