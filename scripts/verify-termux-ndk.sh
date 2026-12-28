#!/usr/bin/env bash
# Confirm that Termux host clang/lld are Android Bionic AArch64 binaries and
# do not depend on glibc host libraries.
set -Eeuo pipefail

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

BIN_DIR="${1:-}"
[ -n "$BIN_DIR" ] || die "usage: $0 <toolchain-bin-dir>"
[ -d "$BIN_DIR" ] || die "bin directory not found: $BIN_DIR"

need() { command -v "$1" >/dev/null 2>&1 || die "missing command: $1"; }
need file
need readelf

check_android_aarch64() {
  local path="$1"
  local name
  name="$(basename "$path")"
  [ -e "$path" ] || die "missing binary: $path"

  # Resolve clang++ / ld.lld symlinks to the real ELF.
  local real="$path"
  if [ -L "$path" ]; then
    real="$(readlink -f "$path")"
  fi
  [ -f "$real" ] || die "$name does not resolve to a file: $path"

  local info
  info="$(file -b "$real")"
  printf '%s: %s\n' "$name" "$info"
  printf '%s\n' "$info" | grep -Eq 'ELF 64-bit LSB .*ARM aarch64' || \
    die "$name is not an ELF 64-bit LSB ARM aarch64 binary"

  local header
  header="$(readelf -h "$real")"
  printf '%s\n' "$header" | grep -q 'AArch64' || die "$name ELF machine is not AArch64"

  local interp
  interp="$(readelf -l "$real" | awk '/Requesting program interpreter/ { gsub(/[\[\]]/, "", $NF); print $NF }')"
  printf '%s interpreter: %s\n' "$name" "${interp:-<none>}"
  [ "$interp" = "/system/bin/linker64" ] || \
    die "$name interpreter is '${interp:-missing}', expected /system/bin/linker64"

  printf '=== readelf -d %s ===\n' "$name"
  readelf -d "$real"

  if readelf -d "$real" | grep -Eq 'libc\.so\.6|libstdc\+\+\.so|libgcc_s\.so|ld-linux|libm\.so\.6'; then
    die "$name depends on a glibc/host library"
  fi
  if readelf -d "$real" | grep -q 'libc++_shared\.so'; then
    die "$name depends on libc++_shared.so; rebuild with ANDROID_STL=c++_static or bundle the library"
  fi
  if readelf -V "$real" 2>/dev/null | grep -q 'GLIBC_'; then
    die "$name is versioned against GLIBC"
  fi
}

for required in clang clang++ lld ld.lld llvm-ar llvm-strip llvm-objcopy; do
  check_android_aarch64 "$BIN_DIR/$required"
done
if [ -e "$BIN_DIR/clang-21" ]; then
  check_android_aarch64 "$BIN_DIR/clang-21"
fi

# Optional tools still have to be real Android AArch64 binaries when present.
for optional in opt llvm-ranlib llvm-nm llvm-objdump llvm-readobj llvm-symbolizer; do
  if [ -e "$BIN_DIR/$optional" ]; then
    check_android_aarch64 "$BIN_DIR/$optional"
  fi
done

printf '\nAll checked tools are Android Bionic AArch64 binaries.\n'
