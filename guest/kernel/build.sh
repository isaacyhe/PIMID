#!/usr/bin/env bash
# build.sh -- builds the guest Linux kernel of PIMID's system mode: stock
# Linux 6.8.12, no patches, no modules, plus PIMID's own driver of its PE
# device (guest/driver), added as drivers/misc/pimid and built in
# (CONFIG_PIMID_PE). Needs no root. Two kernels (profiles):
#   default   config-6.8.12: x86_64_defconfig plus pimid.fragment
#   trimmed   config-6.8.12-trimmed: the same plus trimmed.fragment, which
#             leaves out graphics (DRM), sound and USB; a smaller kernel
#             with a shorter boot (os_config.kernel_profile picks one)
#
# Usage: guest/kernel/build.sh [options]
#   --profile P      default (the default) or trimmed
#   --out DIR        output directory (default: guest/out); the default
#                    kernel lands in DIR/bzImage, with DIR/System.map, the
#                    .config used (DIR/kernel.config) and a build record
#                    (DIR/kernel.record); the trimmed one in
#                    DIR/bzImage-trimmed, DIR/System.map-trimmed,
#                    DIR/kernel-trimmed.config and DIR/kernel-trimmed.record
#   --src FILE       the source tarball linux-6.8.12.tar.xz (default: download
#                    it into DIR/src); its SHA-256 is checked either way
#   --work DIR       build directory (default: DIR/kbuild, or
#                    DIR/kbuild-trimmed); emptied first
#   --jobs N         parallel jobs (default: 8)
#   --regen-config   regenerate the profile's configuration from
#                    x86_64_defconfig and its fragments with this toolchain,
#                    then build
#   --allow-toolchain-mismatch
#                    build even when this toolchain's version lines differ
#                    from the ones the configuration records (the bzImage then
#                    differs from the recorded one)
#
# Reproducibility: the build fixes the kernel's build identity
# (KBUILD_BUILD_TIMESTAMP, _USER, _HOST, _VERSION), so the same tarball,
# configuration and toolchain give the same bzImage, byte for byte, in any
# directory. The configuration records the compiler, assembler and linker
# versions (CONFIG_CC_VERSION_TEXT, CONFIG_GCC_VERSION, CONFIG_AS_VERSION,
# CONFIG_LD_VERSION); a different toolchain is refused unless allowed.
#
# Host tools the kernel build needs besides gcc, make, flex, bison and perl:
# bc and the libelf headers (objtool). When they are missing and apt-get is
# available, the script fetches the Ubuntu packages without root
# (apt-get download + dpkg-deb -x) into DIR/deps.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
KVER=6.8.12
TARBALL=linux-$KVER.tar.xz
TARBALL_URL=https://cdn.kernel.org/pub/linux/kernel/v6.x/$TARBALL
TARBALL_SHA256=19b31956d229b5b9ca5671fa1c74320179682a3d8d00fc86794114b21da86039
OUT="$ROOT/guest/out"; SRC=""; WORK=""; JOBS=8; REGEN=0; ALLOW_TC=0; PROFILE=default
while [ $# -gt 0 ]; do
  case "$1" in
    --profile) PROFILE="$2"; shift 2;;
    --out) OUT="$2"; shift 2;;
    --src) SRC="$2"; shift 2;;
    --work) WORK="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    --regen-config) REGEN=1; shift;;
    --allow-toolchain-mismatch) ALLOW_TC=1; shift;;
    -h|--help) sed -n '2,40p' "$0"; exit 0;;
    *) echo "build.sh: unknown option $1" >&2; exit 2;;
  esac
done
# the profile: its recorded configuration, its fragments and its output names
case "$PROFILE" in
  default) CONFIG="$HERE/config-$KVER"; FRAGMENTS=("$HERE/pimid.fragment"); SFX="";;
  trimmed) CONFIG="$HERE/config-$KVER-trimmed"; FRAGMENTS=("$HERE/pimid.fragment" "$HERE/trimmed.fragment"); SFX="-trimmed";;
  *) echo "build.sh: --profile is default or trimmed, not $PROFILE" >&2; exit 2;;
esac
mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
WORK="${WORK:-$OUT/kbuild$SFX}"

# ---- the source tarball, checked
if [ -z "$SRC" ]; then
  SRC="$OUT/src/$TARBALL"
  if [ ! -f "$SRC" ]; then
    mkdir -p "$OUT/src"
    echo "build.sh: downloading $TARBALL_URL"
    curl -fsSL -o "$SRC.part" "$TARBALL_URL" && mv "$SRC.part" "$SRC"
  fi
fi
got="$(sha256sum "$SRC" | cut -d' ' -f1)"
if [ "$got" != "$TARBALL_SHA256" ]; then
  echo "build.sh: $SRC has SHA-256 $got, not $TARBALL_SHA256 (linux-$KVER.tar.xz from kernel.org)" >&2
  exit 1
fi

# ---- host tools: bc and libelf headers
DEPS="$OUT/deps/root"
need_deps=0
command -v bc >/dev/null 2>&1 || need_deps=1
echo '#include <gelf.h>' | ${HOSTCC:-gcc} -E - >/dev/null 2>&1 || need_deps=1
if [ $need_deps = 1 ] && [ ! -x "$DEPS/usr/bin/bc" ]; then
  command -v apt-get >/dev/null 2>&1 || { echo "build.sh: bc or the libelf headers are missing; install bc and libelf-dev" >&2; exit 1; }
  mkdir -p "$OUT/deps"
  ( cd "$OUT/deps" && apt-get download bc libelf-dev >/dev/null && for d in *.deb; do dpkg-deb -x "$d" root; done )
fi
HOSTFLAGS=()
if [ -x "$DEPS/usr/bin/bc" ]; then
  # objtool links -lelf: use the system's libelf.so.1 (the runtime the headers
  # belong to), never the package's static archive (it needs zlib and zstd)
  L="$DEPS/usr/lib/x86_64-linux-gnu"
  rm -f "$L/libelf.a"
  if [ ! -e "$L/libelf.so" ]; then
    for s in /usr/lib/x86_64-linux-gnu/libelf.so.1 /lib/x86_64-linux-gnu/libelf.so.1; do
      [ -e "$s" ] && { ln -sf "$s" "$L/libelf.so"; break; }
    done
  fi
  export PATH="$DEPS/usr/bin:$PATH"
  HOSTFLAGS=(HOSTCFLAGS="-I$DEPS/usr/include" HOSTLDFLAGS="-L$DEPS/usr/lib/x86_64-linux-gnu")
fi

# ---- the build identity (fixed: no date, user or host of this build)
export KBUILD_BUILD_TIMESTAMP="Thu May 30 00:00:00 UTC 2024"
export KBUILD_BUILD_USER=pimid KBUILD_BUILD_HOST=pimid KBUILD_BUILD_VERSION=1
export LC_ALL=C TZ=UTC
unset KCFLAGS KAFLAGS KCPPFLAGS ARCH CROSS_COMPILE LOCALVERSION 2>/dev/null || true
# pahole is used only for BTF debug information, which the configuration leaves off; pointing PAHOLE at nothing
# keeps CONFIG_PAHOLE_VERSION at 0 on hosts that have pahole installed (else the recorded config would not match)
MK=(make -s ARCH=x86_64 PAHOLE=/nonexistent/pahole "${HOSTFLAGS[@]}")

rm -rf "$WORK"; mkdir -p "$WORK/obj"
echo "build.sh: unpacking $TARBALL into $WORK"
tar -xJf "$SRC" -C "$WORK"
KSRC="$WORK/linux-$KVER"
KOBJ="$WORK/obj"

# ---- PIMID's driver (guest/driver): a new directory drivers/misc/pimid, sourced from the misc menu and built by
#      its Makefile; the kernel's own sources change only by the two lines that hook it in (drivers/misc/Kconfig
#      and drivers/misc/Makefile)
DRV="$ROOT/guest/driver"
mkdir "$KSRC/drivers/misc/pimid"
cp "$DRV/pimid.c" "$DRV/pimid.h" "$DRV/pimid_pe_regs.h" "$DRV/Kconfig" "$DRV/Makefile" "$KSRC/drivers/misc/pimid/"
[ "$(tail -1 "$KSRC/drivers/misc/Kconfig")" = endmenu ] || { echo "build.sh: drivers/misc/Kconfig does not end its menu" >&2; exit 1; }
sed -i '$ i source "drivers/misc/pimid/Kconfig"' "$KSRC/drivers/misc/Kconfig"
printf 'obj-$(CONFIG_PIMID_PE)\t\t+= pimid/\n' >> "$KSRC/drivers/misc/Makefile"

if [ $REGEN = 1 ]; then
  "${MK[@]}" -C "$KSRC" O="$KOBJ" x86_64_defconfig
  ( cd "$KOBJ" && KCONFIG_CONFIG=.config "$KSRC/scripts/kconfig/merge_config.sh" -m -O "$KOBJ" .config "${FRAGMENTS[@]}" >/dev/null )
  "${MK[@]}" -C "$KSRC" O="$KOBJ" olddefconfig
  "${MK[@]}" -C "$KSRC" O="$KOBJ" mod2noconfig
  # every fragment line must have survived: an option set stays set, an option left out stays out
  missing=0
  while IFS= read -r l; do
    case "$l" in
      CONFIG_*=*) grep -qx "$l" "$KOBJ/.config" || { echo "build.sh: $l did not survive olddefconfig" >&2; missing=1; };;
      "# CONFIG_"*" is not set")
        o="${l#\# }"; o="${o%% *}"
        if grep -q "^$o=" "$KOBJ/.config"; then echo "build.sh: $o is set after olddefconfig ($l)" >&2; missing=1; fi;;
    esac
  done < <(cat "${FRAGMENTS[@]}")
  [ $missing = 0 ] || exit 1
  if grep -q '=m$' "$KOBJ/.config"; then echo "build.sh: modules left in the configuration" >&2; exit 1; fi
  cp "$KOBJ/.config" "$CONFIG"
  echo "build.sh: wrote $CONFIG"
else
  cp "$CONFIG" "$KOBJ/.config"
  "${MK[@]}" -C "$KSRC" O="$KOBJ" olddefconfig
  if ! cmp -s "$CONFIG" "$KOBJ/.config"; then
    echo "build.sh: olddefconfig changed $(basename "$CONFIG") with this toolchain:" >&2
    diff "$CONFIG" "$KOBJ/.config" | sed 's/^/  /' | head -20 >&2 || true   # diff ends with 1 when they differ: no error here
    if [ $ALLOW_TC = 0 ]; then
      echo "build.sh: the recorded toolchain is in $(basename "$CONFIG") (CONFIG_CC_VERSION_TEXT); use it, or pass --allow-toolchain-mismatch" >&2
      exit 1
    fi
  fi
fi

echo "build.sh: building the $PROFILE bzImage with $JOBS jobs"
"${MK[@]}" -C "$KSRC" O="$KOBJ" -j"$JOBS" bzImage
cp "$KOBJ/arch/x86/boot/bzImage" "$OUT/bzImage$SFX"
cp "$KOBJ/System.map" "$OUT/System.map$SFX"
cp "$KOBJ/.config" "$OUT/kernel$SFX.config"
{
  echo "kernel linux-$KVER (kernel.org, no patches), profile $PROFILE ($(basename "$CONFIG"))"
  echo "driver_sha256 $(cat "$DRV/pimid.c" "$DRV/pimid.h" "$DRV/pimid_pe_regs.h" "$DRV/Kconfig" "$DRV/Makefile" | sha256sum | cut -d" " -f1) (guest/driver as drivers/misc/pimid)"
  echo "tarball_sha256 $TARBALL_SHA256"
  echo "config_sha256 $(sha256sum < "$KOBJ/.config" | cut -d' ' -f1)"
  echo "bzImage_sha256 $(sha256sum < "$OUT/bzImage$SFX" | cut -d' ' -f1)"
  echo "cc $(${CC:-gcc} --version | head -1)"
  echo "ld $(ld --version | head -1)"
  echo "make $(make --version | head -1)"
  echo "build_timestamp $KBUILD_BUILD_TIMESTAMP"
  echo "banner $(strings "$OUT/bzImage$SFX" | grep -m1 '^6\.8\.12 ' || true)"
} > "$OUT/kernel$SFX.record"
cat "$OUT/kernel$SFX.record"
