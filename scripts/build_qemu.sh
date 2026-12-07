#!/usr/bin/env bash
# build_qemu.sh [user|system|all] : build PIMID's QEMU (QEMU 11.1.2 with every patch in external/qemu-patches/)
# from the one source tree in external/qemu (docs/build.md).
#   user    external/qemu/build/qemu-x86_64: user mode, the binary exec and trace-gen runs use
#           external/qemu/build-isa/qemu-riscv64, qemu-aarch64: the same source and
#           patches for the other PE ISAs (pim.pe.isa: rv64; the build also keeps the
#           aarch64 linux-user target linkable)
#   system  external/qemu/build-system/qemu-system-x86_64: full system (TCG, plugins). It is installed, stripped of
#           its debugging information, with the firmware it needs, into external/qemu-system/bin/ and
#           external/qemu-system/share/qemu/: the binary finds its firmware relative to itself, so that directory
#           can be copied anywhere. The unstripped binary stays in external/qemu/build-system/ (for a debugger)
#   all     every build above (the default)
# The source: an empty external/qemu gets QEMU v11.1.2 (a git clone) and the patches. A tree already there must be a
# git checkout of v11.1.2 (commit 4fc49f46) with either none of the patches applied or all of them.
# Env:  QEMU_JOBS=N     build parallelism (default: nproc)
#       QEMU_OFFLINE=1  configure with --disable-download: the subprojects must already be in external/qemu/subprojects/
#                       (dtc and keycodemapdb for the system build; berkeley-softfloat-3 and berkeley-testfloat-3 for both)
set -euo pipefail
MODE=${1:-all}
case "$MODE" in user|system|all) ;; *) echo "usage: build_qemu.sh [user|system|all]" >&2; exit 2 ;; esac
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
Q=$ROOT/external/qemu
PATCHES=("$ROOT"/external/qemu-patches/0*.patch)
TAG=v11.1.2
COMMIT=4fc49f46dc95d4a27de2509e7fceb2931e91faeb
JOBS=${QEMU_JOBS:-$(nproc)}
# The pinned configure flags. The system build turns off every optional feature, so the binary links only zlib and
# glib whatever the build host has installed, and turns on what PIMID uses: TCG, plugins and 9p file sharing (virtfs).
USER_FLAGS=(--target-list=x86_64-linux-user --enable-plugins --enable-tcg --disable-docs --disable-werror)
# The PE ISA targets: the same flags, one build directory beside the x86 one. aarch64 is part of the
# list because the patches (0017 in particular) must keep every non-x86 linux-user target linking.
ISA_FLAGS=(--target-list=riscv64-linux-user,aarch64-linux-user
           --enable-plugins --enable-tcg --disable-docs --disable-werror)
SYS_FLAGS=(--target-list=x86_64-softmmu --enable-plugins --enable-tcg --disable-docs --disable-werror
           --without-default-features --enable-attr --enable-virtfs)
# The firmware the system binary loads with PIMID's command line (-nic none): the BIOS, the -kernel loader, the
# VAPIC option ROM and the VGA BIOS. A run with a network card would also need its option ROM (efi-e1000.rom).
FIRMWARE=(bios-256k.bin linuxboot_dma.bin kvmvapic.bin vgabios-stdvga.bin)
DOWNLOAD=(); [ -n "${QEMU_OFFLINE:-}" ] && DOWNLOAD=(--disable-download)
die() { echo "build_qemu: $*" >&2; exit 1; }

# 1. The source tree and its patches.
mkdir -p "$Q"
if [ -z "$(ls -A "$Q")" ]; then
  echo "== clone QEMU $TAG into $Q"
  git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://gitlab.com/qemu-project/qemu.git "$Q"
fi
# A tree that is not its own git checkout would sit inside PIMID's checkout, where git apply silently skips it.
[ -e "$Q/.git" ] || die "$Q is not a git checkout of QEMU $TAG (clone it, or empty the directory)"
[ "$(git -C "$Q" rev-parse HEAD)" = "$COMMIT" ] || die "$Q is not QEMU $TAG (HEAD $(git -C "$Q" rev-parse HEAD), expected $COMMIT)"
if cat "${PATCHES[@]}" | git -C "$Q" apply --check 2> /dev/null; then
  for p in "${PATCHES[@]}"; do git -C "$Q" apply "$p"; echo "applied $(basename "$p")"; done
else
  # Already patched? Undo every patch, last first, on a copy of the files they touch.
  T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
  git -C "$T" init -q
  for p in "${PATCHES[@]}"; do git -C "$Q" apply --numstat "$p"; done | awk '{print $3}' | sort -u | while read -r f; do
    [ -e "$Q/$f" ] && (cd "$Q" && cp --parents "$f" "$T/")
  done
  for ((i = ${#PATCHES[@]} - 1; i >= 0; i--)); do
    git -C "$T" apply -R "${PATCHES[$i]}" 2> /dev/null \
      || die "$Q is neither a clean $TAG tree nor one with every patch applied ($(basename "${PATCHES[$i]}") does not undo)"
  done
  echo "patches: all ${#PATCHES[@]} already applied"
fi

# 2. Configure (once per build directory, with the pinned flags) and build.
build() {  # build DIR TARGET FLAGS...
  local d=$1 t=$2; shift 2
  if [ -f "$Q/$d/build.ninja" ]; then
    for f in "$@"; do grep -qF -- "'$f'" "$Q/$d/config.status" || die "$Q/$d was configured without $f (remove it and rerun)"; done
  else
    mkdir -p "$Q/$d"
    (cd "$Q/$d" && ../configure "$@" "${DOWNLOAD[@]}") > "$Q/$d.configure.log" 2>&1 \
      || { tail -20 "$Q/$d.configure.log"; die "configure failed (see $Q/$d.configure.log)"; }
  fi
  ninja -C "$Q/$d" -j "$JOBS" "$t" > "$Q/$d.build.log" 2>&1 || { tail -20 "$Q/$d.build.log"; die "build failed (see $Q/$d.build.log)"; }
  echo "built $d/$t: $("$Q/$d/$t" --version | sed -n 1p), md5 $(md5sum < "$Q/$d/$t" | cut -c1-32)"
}
# The ISA build directory: one configure (two linux-user targets), two built binaries.
build_isa() {
  local d=build-isa
  if [ -f "$Q/$d/build.ninja" ]; then
    for f in "${ISA_FLAGS[@]}"; do grep -qF -- "'$f'" "$Q/$d/config.status" || die "$Q/$d was configured without $f (remove it and rerun)"; done
  else
    mkdir -p "$Q/$d"
    (cd "$Q/$d" && ../configure "${ISA_FLAGS[@]}" "${DOWNLOAD[@]}") > "$Q/$d.configure.log" 2>&1 \
      || { tail -20 "$Q/$d.configure.log"; die "configure failed (see $Q/$d.configure.log)"; }
  fi
  ninja -C "$Q/$d" -j "$JOBS" qemu-riscv64 qemu-aarch64 > "$Q/$d.build.log" 2>&1 \
    || { tail -20 "$Q/$d.build.log"; die "build failed (see $Q/$d.build.log)"; }
  for t in qemu-riscv64 qemu-aarch64; do
    echo "built $d/$t: $("$Q/$d/$t" --version | sed -n 1p), md5 $(md5sum < "$Q/$d/$t" | cut -c1-32)"
  done
}
if [ "$MODE" != system ]; then
  build build qemu-x86_64 "${USER_FLAGS[@]}"
  build_isa
fi
if [ "$MODE" != user ]; then
  build build-system qemu-system-x86_64 "${SYS_FLAGS[@]}"
  # 3. Install the system binary and its firmware (bin/ and share/qemu/: the layout QEMU searches from the binary),
  #    outside the QEMU tree (whose own system/ directory holds sources). The installed binary is stripped:
  #    --strip-all removes the symbol table and the debugging information and keeps the dynamic symbol table, so
  #    plugins still find the functions QEMU exports to them.
  I=$ROOT/external/qemu-system
  mkdir -p "$I/bin" "$I/share/qemu"
  rm -f "$I/bin/qemu-system-x86_64"
  strip --strip-all -o "$I/bin/qemu-system-x86_64" "$Q/build-system/qemu-system-x86_64"
  chmod 755 "$I/bin/qemu-system-x86_64"
  for f in "${FIRMWARE[@]}"; do install -m 644 "$Q/pc-bios/$f" "$I/share/qemu/"; done
  echo "installed $I: bin/qemu-system-x86_64 (stripped; unstripped in $Q/build-system/) and share/qemu/{${FIRMWARE[*]}}"
  (cd "$I" && md5sum bin/qemu-system-x86_64 "${FIRMWARE[@]/#/share/qemu/}")
fi
