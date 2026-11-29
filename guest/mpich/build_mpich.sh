#!/usr/bin/env bash
# build_mpich.sh -- builds MPICH 4.3.2 for OS mode from the release tarball, without root: the MPI library, the
# compiler wrappers and Hydra's mpiexec, for MPI programs whose ranks are processes of the guest (host ranks).
#
# Usage: guest/mpich/build_mpich.sh [options]
#   --prefix DIR     install directory (default: external/mpich, where guest/image/build_initramfs.sh looks)
#   --src FILE       mpich-4.3.2.tar.gz (SHA-256 checked; downloaded into the build directory when not given)
#   --work DIR       build directory (default: a new directory under ${TMPDIR:-/tmp}, removed at the end); the
#                    build runs through the link /tmp/pimid-mpich-4.3.2 to it, one build at a time per host
#                    (Hydra keeps its configure line in mpiexec, so the build's path must be the same everywhere)
#   --jobs N         parallel jobs (default 8)
#   --keep-work      keep the build directory
#
# The build:
#   device ch3, channel nemesis   ranks on one machine exchange messages through shared memory (/dev/shm); the
#                                 channel's TCP module is built in but carries nothing while every rank is on one
#                                 machine, so the guest needs no network card (only its loopback interface)
#   process manager Hydra         mpiexec starts the ranks by fork (-launcher fork); mpiexec and its proxy talk
#                                 over the loopback interface
#   no Fortran, no MPI-IO (ROMIO), no GPU support, no static libraries, no documentation; MPICH's own copy of hwloc
#   without its I/O discovery (the build host's hwloc, libpciaccess, libudev, CUDA or Level Zero are never used: the
#   library needs only the C library), its own datatype engine (dataloop)
#
# MPICH is configured for the guest's paths (prefix /usr, libraries in /usr/lib/x86_64-linux-gnu), so the library,
# mpiexec and its proxy are the same files wherever this build runs; ELF files are stripped (--strip-unneeded). The
# install in PREFIX:
#   bin/       mpicc, mpicxx (compiler wrappers), mpiexec and mpirun (-> mpiexec.hydra), hydra_pmi_proxy, mpichversion
#   include/   mpi.h, mpi_proto.h, mpicxx.h
#   lib/       libmpi.so.12 (and its links libmpi.so, libmpich.so, ...)
#   mpich.record  the sources, options, host toolchain and the SHA-256 of what a guest image takes
# The compiler wrappers find the headers and libraries relative to their own directory, and link a program without
# a run path: the program finds libmpi.so.12 in the guest's /usr/lib/x86_64-linux-gnu, where the image puts it.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
VER=4.3.2
URL=https://www.mpich.org/static/downloads/$VER/mpich-$VER.tar.gz
SHA=47d774587a7156a53752218c811c852e70ac44db9c502dc3f399b4cb817e3818
CONFIG=(--prefix=/usr --libdir=/usr/lib/x86_64-linux-gnu --sysconfdir=/etc
        --with-device=ch3:nemesis --with-pm=hydra --with-hwloc=embedded --with-datatype-engine=dataloop
        --without-cuda --without-hip --without-ze --with-wrapper-dl-type=none
        --disable-io --disable-pci --disable-libudev
        --disable-fortran --disable-romio --disable-doc --disable-static --enable-shared
        CC=gcc CXX=g++)

PREFIX="$ROOT/external/mpich"; SRC=""; WORK=""; JOBS=8; KEEP=0
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2;;
    --src) SRC="$2"; shift 2;;
    --work) WORK="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    --keep-work) KEEP=1; shift;;
    -h|--help) sed -n '2,32p' "$0"; exit 0;;
    *) echo "build_mpich.sh: unknown option $1" >&2; exit 2;;
  esac
done
for t in gcc g++ make perl python3 strip; do
  command -v "$t" >/dev/null || { echo "build_mpich.sh: $t is missing" >&2; exit 1; }
done
mkdir -p "$PREFIX"; PREFIX="$(cd "$PREFIX" && pwd)"
export LC_ALL=C TZ=UTC
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1717027200}"
if [ -z "$WORK" ]; then WORK="$(mktemp -d "${TMPDIR:-/tmp}/pimid_mpich.XXXXXX")"; else mkdir -p "$WORK"; fi
WORK="$(cd "$WORK" && pwd)"
[ "$KEEP" = 1 ] || trap 'rm -rf "$WORK"' EXIT
if [ -z "$SRC" ]; then
  SRC="$WORK/mpich-$VER.tar.gz"
  curl -fsSL -o "$SRC" "$URL"
fi
got="$(sha256sum "$SRC" | cut -d' ' -f1)"
[ "$got" = "$SHA" ] || { echo "build_mpich.sh: $SRC has SHA-256 $got, not $SHA" >&2; exit 1; }

echo "build_mpich.sh: MPICH $VER into $PREFIX (build in $WORK, $JOBS jobs)"
tar -xzf "$SRC" -C "$WORK"
# The build runs at one fixed path, LINK, a link to WORK: Hydra keeps its configure line (with MPICH's include
# directories) in mpiexec and its proxy, so the build's path is part of those files. One build at a time per host.
LINK="/tmp/pimid-mpich-$VER"
exec 9>"$LINK.lock"
flock 9
if [ -e "$LINK" ] && [ ! -L "$LINK" ]; then echo "build_mpich.sh: $LINK exists and is not a link" >&2; exit 1; fi
ln -sfn "$WORK" "$LINK"
[ "$KEEP" = 1 ] && trap 'rm -f "$LINK"' EXIT || trap 'rm -f "$LINK"; rm -rf "$WORK"' EXIT
S="$LINK/mpich-$VER"
# gcc and g++ for the build are the host's, called through two small scripts that add -ffile-prefix-map, so neither
# path of the build reaches a compiled file (MPICH's include paths are absolute, and file names of headers end up in
# assertion messages). The flag is not in CFLAGS: MPICH records CC and CFLAGS in the library and the wrappers.
mkdir -p "$WORK/cc"
for c in gcc g++; do
  printf '#!/bin/sh\nexec %s -ffile-prefix-map=%s=. -ffile-prefix-map=%s=. "$@"\n' "$(command -v $c)" "$S" \
         "$WORK/mpich-$VER" > "$WORK/cc/$c"
  chmod +x "$WORK/cc/$c"
done
export PATH="$WORK/cc:$PATH"
cd "$S"   # through the link: configure and make see the fixed path
./configure "${CONFIG[@]}" > "$WORK/configure.log" 2>&1 || { tail -40 "$WORK/configure.log"; exit 1; }
make -j "$JOBS" > "$WORK/make.log" 2>&1 || { grep -a -B2 -A10 "error:\|Error " "$WORK/make.log" | head -60; exit 1; }
D="$WORK/destdir"
rm -rf "$D"
make install DESTDIR="$D" > "$WORK/install.log" 2>&1 || { tail -40 "$WORK/install.log"; exit 1; }
cd "$ROOT"
# what the guest image takes: no path of this build, and only the C library's parts as dependencies
for f in "$D"/usr/bin/mpiexec.hydra "$D"/usr/bin/hydra_pmi_proxy "$D"/usr/lib/x86_64-linux-gnu/libmpi.so.12; do
  if grep -a -q -F "$WORK" "$f"; then echo "build_mpich.sh: $f holds the build directory's path" >&2; exit 1; fi
  for n in $(readelf -d "$f" | sed -nE 's/.*\(NEEDED\).*\[(.*)\]/\1/p'); do
    case "$n" in libc.so.6|libm.so.6|ld-linux-x86-64.so.2) ;;
      *) echo "build_mpich.sh: $f needs $n (only the C library is expected)" >&2; exit 1;; esac
  done
done

# PREFIX: bin/, include/, lib/ (libtool's .la files and the pkg-config directory dropped)
rm -rf "$PREFIX"; mkdir -p "$PREFIX/lib"
cp -a "$D/usr/bin" "$D/usr/include" "$PREFIX/"
( cd "$D/usr/lib/x86_64-linux-gnu" && find . -maxdepth 1 \( -name 'lib*.so*' \) -print0 | xargs -0 cp -a -t "$PREFIX/lib" )
[ -d "$D/etc" ] && cp -a "$D/etc" "$PREFIX/etc"
for f in "$PREFIX"/bin/* "$PREFIX"/lib/*; do
  [ -L "$f" ] && continue
  if head -c 4 "$f" | grep -q 'ELF'; then strip --strip-unneeded "$f"; fi
done
# the compiler wrappers: their prefix is the directory above their own (through any link to them), not /usr
for w in "$PREFIX"/bin/mpicc "$PREFIX"/bin/mpicxx; do
  [ -f "$w" ] || { echo "build_mpich.sh: no $(basename "$w") installed" >&2; exit 1; }
  sed -i -e 's|^prefix=/usr$|prefix="$(cd "$(dirname "$(readlink -f "$0")")/.." \&\& pwd)"|' \
         -e 's|^exec_prefix=/usr$|exec_prefix=${prefix}|' \
         -e 's|^sysconfdir=/etc$|sysconfdir=${prefix}/etc|' \
         -e 's|^includedir=/usr/include$|includedir=${prefix}/include|' \
         -e 's|^libdir=/usr/lib/x86_64-linux-gnu$|libdir=${prefix}/lib|' "$w"
  [ "$(grep -c -e '^prefix="\$(cd' -e '^exec_prefix=\${prefix}$' -e '^sysconfdir=\${prefix}/etc$' \
       -e '^includedir=\${prefix}/include$' -e '^libdir=\${prefix}/lib$' "$w")" = 5 ] \
    || { echo "build_mpich.sh: $(basename "$w"): the directory lines were not as expected" >&2; exit 1; }
done

sha() { sha256sum < "$1" | cut -d' ' -f1; }
{
  echo "mpich $VER tarball_sha256 $SHA"
  echo "configure ${CONFIG[*]}"
  echo "host_cc $(gcc --version | head -1)"
  echo "host_cxx $(g++ --version | head -1)"
  echo "host_ld $(ld --version | head -1)"
  echo "host_libc $(ldd --version 2>&1 | head -1)"
  echo "source_date_epoch $SOURCE_DATE_EPOCH"
  for f in $(cd "$PREFIX" && find bin lib include -type f | sort); do
    echo "file $f sha256 $(sha "$PREFIX/$f")"
  done
} > "$PREFIX/mpich.record"
head -3 "$PREFIX/mpich.record"
echo "build_mpich.sh: installed $(du -sh --apparent-size "$PREFIX" | cut -f1) in $PREFIX"
