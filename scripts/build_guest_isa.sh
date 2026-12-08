#!/usr/bin/env bash
# build_guest_isa.sh -- build a cross-compiled guest for one PE ISA.
#
# What a guest needs: a pinned sysroot of the distribution's libraries for the
# target, the guest MPI shim (libpimid_mpi.so, the same source the native
# build compiles) for the target, and the PIM kernels (serial, OpenMP and MPI)
# compiled with the same flags as the native x86-64 ones.
#
# (1.14.14) The default install is where PIMID looks for an rv64 guest:
# guest-sysroot/noble-riscv64/, guest-shim/rv64/ and
# benchmarks/pim_kernels/<kernel>/rv64/. (1.14.15) aarch64 installs the same
# way under noble-arm64/, guest-shim/aarch64/ and <kernel>/aarch64/.
# OUT=<dir> writes the old layout instead: <dir>/sysroot/, <dir>/lib/ and
# <dir>/bench/<kernel>/.
#
# Usage: scripts/build_guest_isa.sh [--check | --shim-only] [rv64|aarch64]
#          (the default ISA is rv64)
#        --check      rebuild the shim in a scratch directory and compare it
#                     with the tree's copy (size, FNV-1a 64, md5)
#        --shim-only  rebuild and install only the shim and its .sum
# Env:   CXX  the target C++ compiler (default <target>-linux-gnu-g++-13 from
#            PATH: Ubuntu 24.04's cross g++ 13.3.0)
#        OUT  another output directory (the layout above)
#        DEBS a directory of the pinned .deb files (offline); without it they
#            are downloaded from Launchpad
#
# The sysroot is the same package set scripts/fetch_guest_sysroot.sh unpacks
# for x86-64, taken from the target's .deb files: libc6, libexpat1, libffi8,
# libgcc-s1, libgomp1, libstdc++6 and zlib1g, each checked against the sha256
# values below. The C.UTF-8 locale comes from libc-bin, which the pinned set
# does not carry; the guest then runs in its default C locale.
set -euo pipefail

MODE=build
case "${1:-}" in
  --check)     MODE=check; shift ;;
  --shim-only) MODE=shim;  shift ;;
esac
ISA="${1:-rv64}"
[ $# -le 1 ] || { echo "usage: build_guest_isa.sh [--check|--shim-only] [rv64|aarch64]" >&2; exit 2; }
case "$ISA" in
  rv64)    ARCH=riscv64; DEBARCH=riscv64; SYSARCH=riscv64; REF="13.3.0-6ubuntu2~24.04.1" ;;
  aarch64) ARCH=aarch64; DEBARCH=arm64;   SYSARCH=arm64;   REF="13.3.0-6ubuntu2~24.04.1" ;;
  *)       echo "usage: build_guest_isa.sh [--check|--shim-only] [rv64|aarch64]" >&2; exit 2 ;;
esac

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
CXX="${CXX:-$ARCH-linux-gnu-g++-13}"
VER="$(sed -nE 's/^project\(PIMID VERSION ([0-9.]+).*/\1/p' "$ROOT/CMakeLists.txt")"
[ -n "$VER" ] || { echo "build_guest_isa: no project VERSION in $ROOT/CMakeLists.txt" >&2; exit 2; }

# Where each part is installed: the tree's per-ISA paths, or the old
# one-directory layout under OUT.
if [ -n "${OUT:-}" ]; then
  DEST_SYSROOT="$OUT/sysroot"
  DEST_SHIM="$OUT/lib"
  KERNEL_OUT="$OUT/bench/"
  KERNEL_SUBDIR=""
  MPI_INCLUDE="$OUT/include"
else
  DEST_SYSROOT="$ROOT/guest-sysroot/noble-$SYSARCH"
  DEST_SHIM="$ROOT/guest-shim/$ISA"
  KERNEL_OUT="$ROOT/benchmarks/pim_kernels/"
  KERNEL_SUBDIR="$ISA"
  MPI_INCLUDE=""   # a scratch directory: the tree carries no generated header
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pimid-guest-$ISA.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

# The pinned packages, the same set and versions as fetch_guest_sysroot.sh.
# (1.14.14) The sha256 values are part of the script: DEBS=<dir> is checked
# against them too, not against a sums file the user supplies. (1.14.15) the
# same package versions for aarch64, with that target's own sums.
PKGS=(
  "libc6_2.39-0ubuntu8.9_${DEBARCH}.deb"
  "libexpat1_2.6.1-2ubuntu0.6_${DEBARCH}.deb"
  "libffi8_3.4.6-1build1_${DEBARCH}.deb"
  "libgcc-s1_14.2.0-4ubuntu2~24.04.1_${DEBARCH}.deb"
  "libgomp1_14.2.0-4ubuntu2~24.04.1_${DEBARCH}.deb"
  "libstdc++6_14.2.0-4ubuntu2~24.04.1_${DEBARCH}.deb"
  "zlib1g_1.3.dfsg-3.1ubuntu2.2_${DEBARCH}.deb"
)
if [ "$ISA" = aarch64 ]; then
  SUMS=(
    "ad109797c5f78a5eeb6d4c296bfbaae68b239111a0c9ac0eb97b8d430284ac45"
    "9782206e359ccd50dd5686c2fd5182ed87c777a6d76b0269e38e89dbaac9f3b2"
    "a4d4607144bc599328a913d7312761fd8f4a650d67c7d5058f1f3667d771d37c"
    "5b191f79ad985a9a653dbba45214619f729f9178a9bdf92f7c68db06c50d070b"
    "cd49d2e8834d41a6618f097b678980defeebc47271bc7c5aa8ea2c2f1a53b7a6"
    "f84a05ac45a6884109b6527e911081a38263b89e042fc94a338cf975f61a330c"
    "e55ab3b4fb7b6edc4a628e28ec13f8780b08abe427d33ae148f030d8586d0e9a"
  )
else
  SUMS=(
    "54d1bac0f6450c32492f0faac71b170f1c265efe8e143fa83421c2ef389036e2"
    "1a75415cf4f88e72cf1f053442b934d81fff08feca199c46f7c7ecb8e7c6622e"
    "79fca5a3638c96be9a338d04f4d86eacf65b8edd589c0fb68f68a03c04f29fdd"
    "5207ba1a3ee99efdff2dd97db4e4d77cab6ed0870ea394581c200d27ba2bae9f"
    "a0c18a7da07b7141177753b89952c59d1df1ed3084ef32c148a8bdb4fa106f0f"
    "3827722bb15d0776e431970de853735c219475e921b04eb83115c0ca3c762d03"
    "652e677877ccb9011ec9e0bf3e6c3d3a3731d8230f108401eeb131456f802dfe"
  )
fi
URL="https://launchpad.net/ubuntu/+archive/primary/+files"

die() { echo "build_guest_isa: $*" >&2; exit 1; }

# The compiler is the reference for the shim and the kernels; the version
# check is the one build_guest_shim.sh makes for the native build.
check_compiler() {
  command -v "$CXX" >/dev/null 2>&1 \
    || { echo "build_guest_isa: $CXX not found; install g++-13-$ARCH-linux-gnu (Ubuntu 24.04) or set CXX" >&2; exit 2; }
  local ver_line
  ver_line="$("$CXX" --version | head -1)"
  case "$ver_line" in
    *"$REF"*) ;;
    *) echo "build_guest_isa: needs Ubuntu 24.04's cross g++ $REF for $ISA; $CXX is: $ver_line" >&2; exit 2 ;;
  esac
}

# The pinned packages: a copy from DEBS, or a download from Launchpad.
fetch() {   # $1 = file name
  if [ -n "${DEBS:-}" ]; then
    [ -f "$DEBS/$1" ] || die "$DEBS/$1 is missing"
    cp "$DEBS/$1" "$TMP/$1"
    return
  fi
  local enc="${1//~/%7E}"
  if command -v curl >/dev/null; then curl -fsSL -o "$TMP/$1" "$URL/$enc"
  elif command -v wget >/dev/null; then wget -q -O "$TMP/$1" "$URL/$enc"
  else die "needs curl or wget to download the pinned packages (or set DEBS)"; fi
}

unpack() {  # $1 = .deb
  if command -v dpkg-deb >/dev/null; then dpkg-deb -x "$1" "$TMP/root"; return; fi
  local d="$TMP/ar.$$"; mkdir -p "$d"; (cd "$d" && ar x "$1")
  case "$(ls "$d"/data.tar.* | head -1)" in
    *.zst) tar --zstd -xf "$d"/data.tar.zst -C "$TMP/root" ;;
    *.xz)  tar -xJf "$d"/data.tar.xz -C "$TMP/root" ;;
    *)     tar -xf "$(ls "$d"/data.tar.* | head -1)" -C "$TMP/root" ;;
  esac
  rm -rf "$d"
}

# 1. The sysroot: verify every package, unpack it, and write the metadata
# PIMID checks (the name-service files and the empty Python directories).
prepare_sysroot() {
  mkdir -p "$TMP/root"
  local p f want got i=0
  for p in "${PKGS[@]}"; do
    f=$p; want=${SUMS[$i]}; i=$((i + 1))
    fetch "$f"
    got="$(sha256sum "$TMP/$f" | cut -d' ' -f1)"
    [ "$got" = "$want" ] || die "$f: sha256 $got, expected $want -- refusing"
    echo "build_guest_isa: $f: sha256 ok ($(stat -c %s "$TMP/$f") bytes)"
    unpack "$TMP/$f"
  done
  # merged /usr, as the distribution: the guest asks for /lib/... and /lib64/...
  ln -sfn usr/lib "$TMP/root/lib"
  mkdir -p "$TMP/root/usr/lib64"
  ln -sfn usr/lib64 "$TMP/root/lib64"
  # the system's Python package directories are empty for the guest (the native
  # sysroot does the same)
  mkdir -p "$TMP/root/usr/lib/python3/dist-packages" "$TMP/root/usr/local/lib/python3.12/dist-packages"
  # the guest's name-service files (PIMID checks them at launch, src/main.cpp kGuestEtcFiles)
  mkdir -p "$TMP/root/etc"
  printf '%s' '# PIMID guest: name-service lookups read the files of this directory only (no daemon, no host module)
passwd:         files
group:          files
shadow:         files
gshadow:        files
hosts:          files
networks:       files
protocols:      files
services:       files
ethers:         files
rpc:            files
netgroup:       files
' > "$TMP/root/etc/nsswitch.conf"
  printf '%s' 'root:x:0:0:root:/root:/bin/sh
pimid:x:1000:1000:pimid:/home/pimid:/bin/sh
' > "$TMP/root/etc/passwd"
  printf '%s' 'root:x:0:
pimid:x:1000:
' > "$TMP/root/etc/group"
  # the record PIMID checks before each launch (the libraries a guest loads)
  ( cd "$TMP/root" && md5sum "usr/lib/$ARCH-linux-gnu/ld-linux-$ARCH"*.so.1 "usr/lib/$ARCH-linux-gnu/libc.so.6" \
      "usr/lib/$ARCH-linux-gnu/libm.so.6" "usr/lib/$ARCH-linux-gnu/libgcc_s.so.1" \
      "usr/lib/$ARCH-linux-gnu/libgomp.so.1.0.0" "usr/lib/$ARCH-linux-gnu/libstdc++.so.6.0.33" \
      "usr/lib/$ARCH-linux-gnu/libz.so.1.3" "usr/lib/$ARCH-linux-gnu/libexpat.so.1.9.1" \
      "usr/lib/$ARCH-linux-gnu/libffi.so.8.1.4" > MANIFEST.md5 )
}

# (1.14.14) Replace the directory whole: a file of an earlier package set does
# not survive, so the tree never holds a mix of two sysroots.
install_sysroot() {
  [ -n "$DEST_SYSROOT" ] || die "empty sysroot destination"
  mkdir -p "$(dirname "$DEST_SYSROOT")"
  rm -rf "$DEST_SYSROOT.new"
  mv "$TMP/root" "$DEST_SYSROOT.new"
  rm -rf "$DEST_SYSROOT"
  mv "$DEST_SYSROOT.new" "$DEST_SYSROOT"
}

# 2. The guest MPI shim: the flags of scripts/build_guest_shim.sh, cross-compiled.
build_shim() {   # $1 = scratch directory for the object and the library
  local d=$1
  "$CXX" -DPIMID_VERSION="\"$VER\"" -Dpimid_mpi_EXPORTS -I"$ROOT/include" -I"$ROOT/src" \
      -Wall -Wextra -O3 -DNDEBUG -std=c++17 -fPIC -fvisibility=default -Wall -Wextra -O2 -Wno-unused-parameter \
      -c "$ROOT/src/parallel_abstraction/pimid_mpi.cpp" -o "$d/pimid_mpi.o"
  "$CXX" -fPIC -Wall -Wextra -O3 -DNDEBUG -shared -Wl,-soname,libpimid_mpi.so \
      -o "$d/libpimid_mpi.so" "$d/pimid_mpi.o" -ldl
}
fnv1a64() {
  python3 -I -c 'import sys
h=0xcbf29ce484222325
for b in open(sys.argv[1],"rb").read():
    h=((h^b)*0x100000001b3)&0xffffffffffffffff
print("0x%016x"%h)' "$1"
}
install_shim() {   # $1 = directory holding the built libpimid_mpi.so
  mkdir -p "$DEST_SHIM"
  cp "$1/libpimid_mpi.so" "$DEST_SHIM/libpimid_mpi.so"
  chmod 0755 "$DEST_SHIM/libpimid_mpi.so"
  local size fnv md5
  size=$(stat -c %s "$DEST_SHIM/libpimid_mpi.so")
  fnv=$(fnv1a64 "$DEST_SHIM/libpimid_mpi.so")
  md5=$(md5sum "$DEST_SHIM/libpimid_mpi.so" | cut -d' ' -f1)
  echo "libpimid_mpi.so size=$size fnv1a64=$fnv md5=$md5 version=$VER compiler=$("$CXX" --version | head -1)" \
      > "$DEST_SHIM/libpimid_mpi.so.sum"
  cat "$DEST_SHIM/libpimid_mpi.so.sum"
}

# 3. The MPI header the kernels include, and the kernels themselves.
build_kernels() {
  local inc="$MPI_INCLUDE"
  if [ -z "$inc" ]; then inc="$TMP/include"; fi
  mkdir -p "$inc"
  cp "$ROOT/include/parallel_abstraction/pimid_mpi.h" "$inc/mpi.h"
  local mpi_lib="$DEST_SHIM"
  make -C "$ROOT/benchmarks/pim_kernels" -k \
      ISA="$ISA" CXX="$CXX" MPICXX="$CXX" OUT="$KERNEL_OUT" SUBDIR="$KERNEL_SUBDIR" \
      MPI_INC="-I$inc" MPI_LDFLAGS="-L$mpi_lib -l:libpimid_mpi.so" \
      serial omp mpi || true
}

kernel_path() {   # $1 = kernel, $2 = variant suffix
  if [ -n "$KERNEL_SUBDIR" ]; then
    echo "$KERNEL_OUT$1/$KERNEL_SUBDIR/$1$2"
  else
    echo "$KERNEL_OUT$1/$1$2"
  fi
}

installed_shim_check() {
  local ref="$ROOT/guest-shim/$ISA/libpimid_mpi.so"
  [ -f "$ref" ] || die "guest-shim/$ISA/libpimid_mpi.so is missing"
  local size fnv md5 rsize rfnv rmd5
  size=$(stat -c %s "$TMP/build/libpimid_mpi.so")
  fnv=$(fnv1a64 "$TMP/build/libpimid_mpi.so")
  md5=$(md5sum "$TMP/build/libpimid_mpi.so" | cut -d' ' -f1)
  rsize=$(stat -c %s "$ref")
  rfnv=$(fnv1a64 "$ref")
  rmd5=$(md5sum "$ref" | cut -d' ' -f1)
  if [ "$size" = "$rsize" ] && [ "$fnv" = "$rfnv" ] && [ "$md5" = "$rmd5" ]; then
    echo "build_guest_isa: guest-shim/$ISA/libpimid_mpi.so rebuilds identically (size=$size fnv1a64=$fnv md5=$md5 version=$VER)"
    exit 0
  fi
  echo "build_guest_isa: guest-shim/$ISA/libpimid_mpi.so differs from a rebuild:" \
       "size $size vs $rsize, fnv1a64 $fnv vs $rfnv, md5 $md5 vs $rmd5" >&2
  exit 1
}

case "$MODE" in
  check)
    check_compiler
    mkdir -p "$TMP/build"
    build_shim "$TMP/build"
    installed_shim_check
    ;;
  shim)
    check_compiler
    mkdir -p "$TMP/build"
    build_shim "$TMP/build"
    install_shim "$TMP/build"
    echo "build_guest_isa: $ISA guest shim ready in $DEST_SHIM"
    ;;
  build)
    # The packages come first: they are the same for every compiler, and a
    # bad download or a wrong package set is reported before the build starts.
    prepare_sysroot
    check_compiler
    install_sysroot
    mkdir -p "$TMP/build"
    build_shim "$TMP/build"
    install_shim "$TMP/build"
    build_kernels
    # The kernels the tests require; a missing one fails the build, the rest
    # are reported and skipped.
    missing=""
    for k in stream_triad gemv histogram stencil_2d bfs; do
      for v in "" _omp _mpi; do
        [ -x "$(kernel_path "$k" "$v")" ] || missing="$missing $k$v"
      done
    done
    if [ -n "$KERNEL_SUBDIR" ]; then
      built=$(find "$ROOT/benchmarks/pim_kernels" -path "*/$KERNEL_SUBDIR/*" -type f -perm -u+x | wc -l)
      echo "build_guest_isa: $ISA guest ready: guest-sysroot/noble-$SYSARCH, guest-shim/$ISA and benchmarks/pim_kernels/<kernel>/$ISA ($built kernel binaries)"
    else
      built=$(find "$OUT/bench" -type f -perm -u+x | wc -l)
      echo "build_guest_isa: $ISA guest ready in $OUT ($built kernel binaries)"
    fi
    if [ -n "$missing" ]; then
      echo "build_guest_isa: missing required kernel binaries:$missing" >&2
      exit 1
    fi
    ;;
esac
