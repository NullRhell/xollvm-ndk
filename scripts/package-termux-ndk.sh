#!/usr/bin/env bash
# Assemble a Termux-ready Android NDK r30 tree whose host toolchain lives in
# toolchains/llvm/prebuilt/linux-aarch64 and runs on Android ARM64 / Bionic.
set -Eeuo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '\n== %s ==\n' "$*"; }

NDK_ROOT="${NDK_ROOT:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
INSTALL_DIR="${INSTALL_DIR:-}"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
STAGE_DIR="${STAGE_DIR:-$ROOT/out/termux-ndk/stage}"
ARCHIVE_NAME="${ARCHIVE_NAME:-xollvm-ndk-termux-aarch64.tar.xz}"
HOST_TAG="${HOST_TAG:-linux-aarch64}"
ANDROID_API="${ANDROID_API:-24}"

[ -n "$NDK_ROOT" ] || die "set NDK_ROOT to the extracted Android NDK r30"
[ -n "$INSTALL_DIR" ] || die "set INSTALL_DIR to the cross-compiled xOLLVM prefix"
[ -d "$NDK_ROOT" ] || die "NDK_ROOT does not exist: $NDK_ROOT"
[ -x "$INSTALL_DIR/bin/clang" ] || die "INSTALL_DIR is missing bin/clang: $INSTALL_DIR"
[ -f "$NDK_ROOT/source.properties" ] || die "NDK source.properties missing"
grep -q 'Pkg.ReleaseName *= *r30' "$NDK_ROOT/source.properties" || \
  die "packaging requires Android NDK r30"
grep -q '30.0.16248370' "$NDK_ROOT/source.properties" || \
  die "packaging requires NDK revision 30.0.16248370"

LINUX_PREBUILT=""
for candidate in \
  "$NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64" \
  "$NDK_ROOT/toolchains/llvm/prebuilt/linux-aarch64"; do
  if [ -d "$candidate/sysroot" ]; then
    LINUX_PREBUILT="$candidate"
    break
  fi
done
[ -n "$LINUX_PREBUILT" ] || die "could not find an NDK LLVM prebuilt with a sysroot"

CLANG_VERSION_DIR=""
if [ -d "$LINUX_PREBUILT/lib/clang" ]; then
  CLANG_VERSION_DIR="$(find "$LINUX_PREBUILT/lib/clang" -mindepth 1 -maxdepth 1 -type d | sort | tail -n 1)"
fi
[ -n "$CLANG_VERSION_DIR" ] || die "NDK clang resource directory is missing"
[ -d "$CLANG_VERSION_DIR/lib/linux" ] || \
  die "Android compiler-rt libs missing under $CLANG_VERSION_DIR/lib/linux"

log "Stage Termux NDK tree"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"
# Copy the official NDK, then rewrite the host prebuilt for linux-aarch64.
cp -a "$NDK_ROOT" "$STAGE_DIR/android-ndk-r30"
NDK_STAGE="$STAGE_DIR/android-ndk-r30"
PREBUILT_ROOT="$NDK_STAGE/toolchains/llvm/prebuilt"
AARCH64_PREBUILT="$PREBUILT_ROOT/$HOST_TAG"

if [ ! -d "$AARCH64_PREBUILT" ]; then
  cp -a "$LINUX_PREBUILT" "$AARCH64_PREBUILT"
fi

# Drop x86_64 host ELFs. Keep scripts, wrappers and the sysroot/runtime libs.
if [ -d "$AARCH64_PREBUILT/bin" ]; then
  while IFS= read -r -d '' host_bin; do
    if file -b "$host_bin" | grep -q 'ELF .* x86-64'; then
      rm -f "$host_bin"
    fi
  done < <(find "$AARCH64_PREBUILT/bin" -type f -print0)
fi
if [ -d "$AARCH64_PREBUILT/python3" ]; then
  # Official python3 is an x86_64 host binary and cannot run on Termux.
  rm -rf "$AARCH64_PREBUILT/python3"
fi
if [ -d "$NDK_STAGE/prebuilt/linux-x86_64" ]; then
  rm -rf "$NDK_STAGE/prebuilt/linux-x86_64"
fi
if [ -d "$PREBUILT_ROOT/linux-x86_64" ] && [ "$LINUX_PREBUILT" != "$AARCH64_PREBUILT" ]; then
  rm -rf "$PREBUILT_ROOT/linux-x86_64"
fi
# Host x86_64 libraries / shader tools cannot run on Termux. Keep lib/clang,
# which holds Android target compiler-rt and runtime archives for every ABI.
if [ -d "$AARCH64_PREBUILT/lib" ]; then
  find "$AARCH64_PREBUILT/lib" -mindepth 1 -maxdepth 1 ! -name clang -exec rm -rf {} +
fi
rm -rf "$AARCH64_PREBUILT/musl" "$AARCH64_PREBUILT/python3"
if [ -d "$NDK_STAGE/shader-tools/linux-x86_64" ]; then
  rm -rf "$NDK_STAGE/shader-tools/linux-x86_64"
fi

log "Overlay cross-compiled xOLLVM host tools"
mkdir -p "$AARCH64_PREBUILT/bin"
install_tool() {
  local name="$1"
  local src="$INSTALL_DIR/bin/$name"
  [ -e "$src" ] || die "built toolchain is missing $name"
  if [ -L "$src" ]; then
    local target
    target="$(readlink "$src")"
    ln -sfn "$target" "$AARCH64_PREBUILT/bin/$name"
  else
    install -m 755 "$src" "$AARCH64_PREBUILT/bin/$name"
  fi
}

# Official NDK r30 ships the compiler as clang-21, with clang/clang++ symlinks.
# Target wrappers are bash scripts that pass --target=<triple><api>.
install -m 755 "$INSTALL_DIR/bin/clang" "$AARCH64_PREBUILT/bin/clang-21"
ln -sfn clang-21 "$AARCH64_PREBUILT/bin/clang"
ln -sfn clang "$AARCH64_PREBUILT/bin/clang++"
for tool in opt lld llvm-ar llvm-strip llvm-nm \
            llvm-objcopy llvm-objdump llvm-readobj llvm-symbolizer; do
  install_tool "$tool"
done
if [ -e "$INSTALL_DIR/bin/llvm-ranlib" ]; then
  install_tool llvm-ranlib
else
  ln -sfn llvm-ar "$AARCH64_PREBUILT/bin/llvm-ranlib"
fi
if [ -e "$INSTALL_DIR/bin/ld.lld" ]; then
  install_tool ld.lld
else
  ln -sfn lld "$AARCH64_PREBUILT/bin/ld.lld"
fi
ln -sfn ld.lld "$AARCH64_PREBUILT/bin/ld"

# Overlay Clang resource headers only. Keep NDK compiler-rt / Android runtimes.
STAGE_CLANG_DIR="$AARCH64_PREBUILT/lib/clang/$(basename "$CLANG_VERSION_DIR")"
[ -d "$STAGE_CLANG_DIR/lib/linux" ] || \
  die "staged Android runtime libs disappeared: $STAGE_CLANG_DIR/lib/linux"
runtime_before="$(find "$STAGE_CLANG_DIR/lib/linux" -type f | wc -l)"
[ "$runtime_before" -ge 20 ] || die "Android runtime lib count looks incomplete: $runtime_before"

if [ -d "$INSTALL_DIR/lib/clang" ]; then
  built_clang_dir="$(find "$INSTALL_DIR/lib/clang" -mindepth 1 -maxdepth 1 -type d | sort | tail -n 1)"
  if [ -d "$built_clang_dir/include" ]; then
    mkdir -p "$STAGE_CLANG_DIR/include"
    cp -a "$built_clang_dir/include/." "$STAGE_CLANG_DIR/include/"
    log "Overlaid Clang resource headers from the xOLLVM build"
  fi
fi
runtime_after="$(find "$STAGE_CLANG_DIR/lib/linux" -type f | wc -l)"
[ "$runtime_after" -eq "$runtime_before" ] || \
  die "Android runtime lib count changed during overlay: $runtime_before -> $runtime_after"

# Keep the official --target wrapper scripts. Recreate any that are missing.
write_wrapper() {
  local name="$1"
  local driver="$2"
  local target="$3"
  local path="$AARCH64_PREBUILT/bin/$name"
  if [ -f "$path" ] && grep -q -- "--target=${target}" "$path"; then
    return 0
  fi
  cat > "$path" <<EOF
#!/usr/bin/env bash
bin_dir=\`dirname "\$0"\`
if [ "\$1" != "-cc1" ]; then
    "\$bin_dir/${driver}" --target=${target} "\$@"
else
    "\$bin_dir/${driver}" "\$@"
fi
EOF
  chmod 755 "$path"
}
for api in 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37; do
  write_wrapper "aarch64-linux-android${api}-clang" clang "aarch64-linux-android${api}"
  write_wrapper "aarch64-linux-android${api}-clang++" clang++ "aarch64-linux-android${api}"
  write_wrapper "armv7a-linux-androideabi${api}-clang" clang "armv7a-linux-androideabi${api}"
  write_wrapper "armv7a-linux-androideabi${api}-clang++" clang++ "armv7a-linux-androideabi${api}"
  write_wrapper "i686-linux-android${api}-clang" clang "i686-linux-android${api}"
  write_wrapper "i686-linux-android${api}-clang++" clang++ "i686-linux-android${api}"
  write_wrapper "x86_64-linux-android${api}-clang" clang "x86_64-linux-android${api}"
  write_wrapper "x86_64-linux-android${api}-clang++" clang++ "x86_64-linux-android${api}"
done
ln -sfn llvm-ar "$AARCH64_PREBUILT/bin/aarch64-linux-android-ar"
ln -sfn llvm-ar "$AARCH64_PREBUILT/bin/arm-linux-androideabi-ar"

grep -q -- "--target=aarch64-linux-android${ANDROID_API}" \
  "$AARCH64_PREBUILT/bin/aarch64-linux-android${ANDROID_API}-clang++" || \
  die "missing aarch64-linux-android${ANDROID_API}-clang++ wrapper"
grep -q -- "--target=armv7a-linux-androideabi${ANDROID_API}" \
  "$AARCH64_PREBUILT/bin/armv7a-linux-androideabi${ANDROID_API}-clang++" || \
  die "missing armv7a-linux-androideabi${ANDROID_API}-clang++ wrapper"
[ -d "$AARCH64_PREBUILT/sysroot" ] || die "sysroot missing from $HOST_TAG prebuilt"

log "Patch NDK host detection for Termux uname -m = aarch64"
python3 - "$NDK_STAGE" "$HOST_TAG" <<'PY'
import pathlib
import sys

ndk = pathlib.Path(sys.argv[1])
host_tag = sys.argv[2]

common = ndk / "build/tools/ndk_bin_common.sh"
text = common.read_text(encoding="utf-8")
old = """HOST_ARCH=$(uname -m)
case $HOST_ARCH in
  arm64) HOST_ARCH=arm64;;
  i?86) HOST_ARCH=x86;;
  x86_64|amd64) HOST_ARCH=x86_64;;
  *) echo "ERROR: Unknown host CPU architecture: $HOST_ARCH"
     exit 1
esac
"""
new = """HOST_ARCH=$(uname -m)
case $HOST_ARCH in
  aarch64|arm64) HOST_ARCH=aarch64;;
  i?86) HOST_ARCH=x86;;
  x86_64|amd64) HOST_ARCH=x86_64;;
  *) echo "ERROR: Unknown host CPU architecture: $HOST_ARCH"
     exit 1
esac
"""
if old not in text:
    raise SystemExit(f"{common}: unexpected HOST_ARCH case block")
text = text.replace(old, new, 1)
old_py = """  ANDROID_NDK_PYTHON=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$HOST_TAG/python3/bin/python3
fi
"""
new_py = """  ANDROID_NDK_PYTHON=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$HOST_TAG/python3/bin/python3
  if [ ! -x "$ANDROID_NDK_PYTHON" ]; then
    ANDROID_NDK_PYTHON=$(command -v python3 || command -v python || true)
  fi
fi
"""
if old_py not in text:
    raise SystemExit(f"{common}: unexpected python path block")
text = text.replace(old_py, new_py, 1)
common.write_text(text, encoding="utf-8")

init_mk = ndk / "build/core/init.mk"
init = init_mk.read_text(encoding="utf-8")
old_init = """    HOST_ARCH := x86
    HOST_ARCH64 := x86_64
"""
new_init = """    HOST_ARCH := x86
    HOST_ARCH64 := x86_64
    ifneq (,$(filter aarch64 arm64,$(shell uname -m)))
        HOST_ARCH := aarch64
        HOST_ARCH64 := aarch64
    endif
"""
if old_init not in init:
    raise SystemExit(f"{init_mk}: unexpected HOST_ARCH default block")
init_mk.write_text(init.replace(old_init, new_init, 1), encoding="utf-8")

cmake_block_old = """if(CMAKE_HOST_SYSTEM_NAME STREQUAL Linux)
  set(ANDROID_HOST_TAG linux-x86_64)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL Darwin)
"""
cmake_block_new = f"""if(CMAKE_HOST_SYSTEM_NAME STREQUAL Linux)
  if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(ANDROID_HOST_TAG {host_tag})
  else()
    set(ANDROID_HOST_TAG linux-x86_64)
  endif()
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL Darwin)
"""
for rel in (
    "build/cmake/android.toolchain.cmake",
    "build/cmake/android-legacy.toolchain.cmake",
):
    path = ndk / rel
    cmake = path.read_text(encoding="utf-8")
    if cmake_block_old not in cmake:
        raise SystemExit(f"{path}: unexpected Linux ANDROID_HOST_TAG block")
    path.write_text(cmake.replace(cmake_block_old, cmake_block_new, 1), encoding="utf-8")

print(f"patched NDK host tag -> {host_tag}")
PY

# ndk-which still comments on the historical linux-x86_64 path; keep it working
# when invoked from the relocated prebuilt tree.
if [ -f "$NDK_STAGE/ndk-which" ]; then
  sed -i 's|prebuilt/linux-x86_64/bin|prebuilt/linux-aarch64/bin|' "$NDK_STAGE/ndk-which"
fi

cat > "$NDK_STAGE/TERMUX.txt" <<EOF
xOLLVM Android NDK r30 for Termux (linux-aarch64)

Host binaries in toolchains/llvm/prebuilt/linux-aarch64/bin are Android
Bionic AArch64 executables (API ${ANDROID_API}+). They will not run on
glibc Linux x86_64.

  pkg install tar xz-utils make python
  tar -xf xollvm-ndk-termux-aarch64.tar.xz
  export ANDROID_NDK_HOME="\$PWD/android-ndk-r30"
  export PATH="\$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-aarch64/bin:\$PATH"

See docs/TERMUX.md in the xollvm-ndk repository for the clang++ / ndk-build
smoke test and xOLLVM flags.
EOF

log "Verify staged host binaries"
bash "$ROOT/scripts/verify-termux-ndk.sh" "$AARCH64_PREBUILT/bin"
if find "$AARCH64_PREBUILT/bin" -type f -exec file {} + | grep -q 'x86-64'; then
  die "linux-aarch64/bin still contains an x86-64 host binary"
fi

# Confirm the official NDK revision survived packaging.
grep -q 'Pkg.ReleaseName *= *r30' "$NDK_STAGE/source.properties" || \
  die "staged source.properties lost the r30 release name"
[ -f "$NDK_STAGE/build/cmake/android.toolchain.cmake" ] || \
  die "staged NDK is missing android.toolchain.cmake"
grep -q "linux-aarch64" "$NDK_STAGE/build/cmake/android.toolchain.cmake" || \
  die "CMake toolchain was not patched for linux-aarch64"
grep -q 'aarch64|arm64' "$NDK_STAGE/build/tools/ndk_bin_common.sh" || \
  die "ndk-build host detection was not patched for aarch64"

mkdir -p "$OUT_DIR"
ARCHIVE="$OUT_DIR/$ARCHIVE_NAME"
log "Create $ARCHIVE"
rm -f "$ARCHIVE" "$ARCHIVE.sha256"
# Multi-threaded xz keeps the GitHub Actions package step inside the job budget.
XZ_OPT="${XZ_OPT:--T0 -6}" tar -C "$STAGE_DIR" -cJf "$ARCHIVE" android-ndk-r30
(
  cd "$OUT_DIR"
  sha256sum "$ARCHIVE_NAME" > "$ARCHIVE_NAME.sha256"
  cat "$ARCHIVE_NAME.sha256"
  ls -lh "$ARCHIVE_NAME" "$ARCHIVE_NAME.sha256"
)

printf 'ARCHIVE=%s\n' "$ARCHIVE"
printf 'ARCHIVE_SHA256=%s\n' "$ARCHIVE.sha256"
