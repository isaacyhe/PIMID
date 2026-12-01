#!/usr/bin/env bash
# build_initramfs.sh -- builds the small guest root image of PIMID's system
# mode, a newc cpio (gzip), without root:
#   /bin, /sbin, /usr/...  busybox 1.36.1, static (pinned tarball, its
#                          defconfig with CONFIG_STATIC=y and tc off)
#   /init                  guest/image/init (the run protocol)
#   /pimid/bin             pimid-run, pimid-roi, kpeek, pimid-numa; PIMID's kernels
#                          stream_triad, gemv, bfs, stencil_2d and histogram,
#                          serial, OpenMP (_omp) and MPI (_mpi), static; the
#                          PE device's builds of them (_pe, _omp_pe, _mpi_pe),
#                          lavamd_omp(_pe) and the checks pimid-pe-test,
#                          pimid-lib-test, pimid-omp-pe-test
#   with the OpenMP target toolchain (--llvm):
#   /pimid/bin             stream_triad, gemv and histogram as OpenMP target
#                          programs (_target) and pimid-omptarget-test (checks
#                          of target offload), dynamically linked
#   /lib64, /lib/x86_64-linux-gnu, /usr/lib/x86_64-linux-gnu
#                          the loader and the shared libraries they load:
#                          the build host's C and C++ runtime, libomp and
#                          libomptarget (with the pimid plugin)
#   with MPICH (--mpich):
#   /pimid/bin             the same MPI kernels built with MPICH (_mpich),
#                          dynamically linked: their ranks are processes
#   /usr/bin, /usr/lib/x86_64-linux-gnu
#                          MPICH's mpiexec (Hydra) and its proxy,
#                          libmpi.so.12, with the loader and the C runtime
#                          they load (no compiler wrappers: the guest has no
#                          compiler)
#   /dev/console           a device node (written by gen_init_cpio)
#
# Usage: guest/image/build_initramfs.sh [options]
#   --out DIR           output directory (default: guest/out). Writes
#                       DIR/initramfs.cpio.gz, DIR/initramfs.files (the guest
#                       paths), DIR/initramfs.record (sources, toolchain,
#                       SHA-256 of every file) and the static programs in
#                       DIR/bin (the same files as /pimid/bin)
#   --linux-src FILE    linux-6.8.12.tar.xz (for usr/gen_init_cpio.c);
#                       default DIR/src, downloaded if missing
#   --busybox-src FILE  busybox-1.36.1.tar.bz2; default DIR/src, downloaded
#                       if missing
#   --jobs N            parallel jobs for busybox (default 8)
#   --llvm DIR          the OpenMP target toolchain (guest/omptarget/
#                       build_llvm.sh --prefix DIR); default external/llvm when
#                       it holds bin/clang, else the image has no target
#                       programs
#   --mpich DIR         MPICH (guest/mpich/build_mpich.sh --prefix DIR);
#                       default external/mpich when it holds bin/mpicxx, else
#                       the image has no MPICH
#
# The MPI variants link PIMID's MPI library (src/parallel_abstraction/
# pimid_mpi.cpp) statically: ranks run as threads of one process, as under
# user mode; the guest sets PIMID_MPI_RANKS. They are compiled against MPICH's
# mpi.h (the ABI the library decodes; MPICH_INC, default
# /usr/include/x86_64-linux-gnu/mpich). The _mpich variants are the same
# sources built with MPICH's mpicxx: their ranks are processes that MPICH's
# mpiexec starts in the guest.
#
# The image does not carry PIMID's version number. The MPI library's
# component stamp in the guest's programs is "guest-" and 16 hex digits of a
# SHA-256 of its two source files (pimid_mpi.cpp, pimid_mpi.h), and the
# record names that stamp, so the same sources give the same image whatever
# the version.
#
# Every file in the cpio carries the same time stamp (SOURCE_DATE_EPOCH,
# default 2024-05-30), owner 0:0, and the cpio is compressed with gzip -n, so
# the same sources and toolchain give the same image.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
KVER=6.8.12
LINUX_URL=https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$KVER.tar.xz
LINUX_SHA256=19b31956d229b5b9ca5671fa1c74320179682a3d8d00fc86794114b21da86039
BBVER=1.36.1
BB_URL=https://busybox.net/downloads/busybox-$BBVER.tar.bz2
BB_SHA256=b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
KERNELS=(stream_triad gemv bfs stencil_2d histogram)

OUT="$ROOT/guest/out"; LSRC=""; BSRC=""; JOBS=8; LLVM=""; MPICH=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2;;
    --linux-src) LSRC="$2"; shift 2;;
    --busybox-src) BSRC="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    --llvm) LLVM="$2"; shift 2;;
    --mpich) MPICH="$2"; shift 2;;
    -h|--help) sed -n '2,62p' "$0"; exit 0;;
    *) echo "build_initramfs.sh: unknown option $1" >&2; exit 2;;
  esac
done
mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
WORK="$OUT/imgbuild"; rm -rf "$WORK"; mkdir -p "$WORK" "$OUT/bin"
export LC_ALL=C TZ=UTC
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1717027200}"
CC="${CC:-gcc}"; CXX="${CXX:-g++}"
MPICH_INC="${MPICH_INC:-/usr/include/x86_64-linux-gnu/mpich}"

fetch() {   # fetch <file or empty> <url> <sha256> -> prints the path
  local f="$1" url="$2" sum="$3"
  if [ -z "$f" ]; then
    f="$OUT/src/${url##*/}"
    if [ ! -f "$f" ]; then mkdir -p "$OUT/src"; curl -fsSL -o "$f.part" "$url" && mv "$f.part" "$f"; fi
  fi
  local got; got="$(sha256sum "$f" | cut -d' ' -f1)"
  [ "$got" = "$sum" ] || { echo "build_initramfs.sh: $f has SHA-256 $got, not $sum" >&2; exit 1; }
  echo "$f"
}
LSRC="$(fetch "$LSRC" "$LINUX_URL" "$LINUX_SHA256")"
BSRC="$(fetch "$BSRC" "$BB_URL" "$BB_SHA256")"

# ---- gen_init_cpio from the kernel tree (writes device nodes without root)
tar -xJf "$LSRC" -C "$WORK" "linux-$KVER/usr/gen_init_cpio.c"
"$CC" -O2 -o "$WORK/gen_init_cpio" "$WORK/linux-$KVER/usr/gen_init_cpio.c"

# ---- busybox, static
tar -xjf "$BSRC" -C "$WORK"
BB="$WORK/busybox-$BBVER"
export KCONFIG_NOTIMESTAMP=1
make -s -C "$BB" defconfig >/dev/null
sed -i -e 's/^# CONFIG_STATIC is not set$/CONFIG_STATIC=y/' \
       -e 's/^CONFIG_TC=y$/# CONFIG_TC is not set/' \
       -e 's/^CONFIG_FEATURE_TC_INGRESS=y$/# CONFIG_FEATURE_TC_INGRESS is not set/' "$BB/.config"
{ yes "" 2>/dev/null || true; } | make -s -C "$BB" oldconfig >/dev/null
grep -qx 'CONFIG_STATIC=y' "$BB/.config" || { echo "build_initramfs.sh: busybox is not configured static" >&2; exit 1; }
make -s -C "$BB" -j"$JOBS" busybox >/dev/null
cp "$BB/busybox" "$WORK/busybox"
cp "$BB/.config" "$OUT/busybox.config"

# ---- PIMID's kernels and the guest tools, static
HOOKS="$ROOT/external/zsim/misc/hooks"
KDIR="$ROOT/benchmarks/pim_kernels"
CXXFLAGS=(-std=c++11 -O2 -Wall -I"$HOOKS")      # benchmarks/pim_kernels/Makefile
LDSTATIC=(-static -Wl,-z,now -lpthread)
# PIMID's MPI library, as scripts/build_guest_shim.sh compiles it, without -fPIC. Its component stamp (PIMID_VERSION
# in pimid_mpi.cpp) is a hash of its sources, not the project's version, so the programs, and the image, are the same
# bytes for the same sources whatever the version number. Nothing reads the stamp inside the guest; the host-side shim
# (guest-shim/libpimid_mpi.so) keeps the version, and pimid checks it there.
MPI_SRC=(include/parallel_abstraction/pimid_mpi.h src/parallel_abstraction/pimid_mpi.cpp)   # sorted
MPI_DEPS="$(cd "$ROOT" && "$CXX" -MM -Iinclude -Isrc -DPIMID_VERSION='"x"' -std=c++17 src/parallel_abstraction/pimid_mpi.cpp \
            | tr -d '\\\n' | tr -s ' ' '\n' | grep -v ':$' | sort | tr '\n' ' ')"
[ "$MPI_DEPS" = "${MPI_SRC[*]} " ] || {
  echo "build_initramfs.sh: pimid_mpi.cpp now includes PIMID sources other than ${MPI_SRC[*]} ($MPI_DEPS): add them to MPI_SRC" >&2
  exit 1; }
MPI_SUMS="$(cd "$ROOT" && for f in "${MPI_SRC[@]}"; do echo "$(sha256sum < "$f" | cut -d' ' -f1) $f"; done)"
STAMP="guest-$(printf '%s\n' "$MPI_SUMS" | sha256sum | cut -c1-16)"
"$CXX" -DPIMID_VERSION="\"$STAMP\"" -I"$ROOT/include" -I"$ROOT/src" \
    -Wall -Wextra -O3 -DNDEBUG -std=c++17 -fvisibility=default -Wall -Wextra -O2 -Wno-unused-parameter \
    -D__libc_start_main=pimid_mpi_libc_start_main \
    -c "$ROOT/src/parallel_abstraction/pimid_mpi.cpp" -o "$WORK/pimid_mpi.o"
"$CXX" -DPIMID_VERSION="\"$STAMP\"" -I"$ROOT/include" -I"$ROOT/src" \
    -Wall -Wextra -O3 -DNDEBUG -std=c++17 -fvisibility=default -Wall -Wextra -O2 -Wno-unused-parameter \
    -D__libc_start_main=pimid_mpi_libc_start_main -DPIMID_FULL_SYSTEM \
    -c "$ROOT/src/parallel_abstraction/pimid_mpi.cpp" -o "$WORK/pimid_mpi_fs.o"
"$CC" -O2 -Wall -c "$HERE/src/mpi_static_start.c" -o "$WORK/mpi_static_start.o"
MPIWRAP=(-Wl,--wrap=__libc_start_main -Wl,--wrap=dlsym)
for k in "${KERNELS[@]}"; do
  "$CXX" "${CXXFLAGS[@]}" -o "$OUT/bin/$k" "$KDIR/$k/$k.c" "${LDSTATIC[@]}"
  "$CXX" "${CXXFLAGS[@]}" -fopenmp -o "$OUT/bin/${k}_omp" "$KDIR/$k/${k}_omp.c" "${LDSTATIC[@]}"
  "$CXX" "${CXXFLAGS[@]}" -DPIMID_MPI_EVERY_RANK -I"$MPICH_INC" -DMPICH_SKIP_MPICXX -o "$OUT/bin/${k}_mpi" \
      "$KDIR/$k/${k}_mpi.c" \
      "$WORK/pimid_mpi.o" "$WORK/mpi_static_start.o" "${MPIWRAP[@]}" "${LDSTATIC[@]}"
done
# libpimid (guest/libpimid) and the kernels whose ROI runs on the PE device: the full-system build of PIMID's
# annotations (-DPIMID_FULL_SYSTEM: the ROI markers open a PIM region; libpimid.a). In <kernel>_omp_pe the OpenMP
# entry points are wrapped, so an OpenMP parallel construct in the region is a launch on the PEs. In <kernel>_pe
# (serial) and <kernel>_mpi_pe (PIMID's MPI library, built for it) the thread of each rank continues on a PE for the
# region. In all three the allocation functions are wrapped (the PE heap). Each runs on the host without the device.
# lib/libpimid.a and the headers stay in OUT for programs built outside the image.
LP="$ROOT/guest/libpimid"
mkdir -p "$OUT/lib" "$OUT/include"
"$CC" -O2 -Wall -I"$LP" -I"$ROOT/guest/driver" -c "$LP/libpimid.c" -o "$WORK/libpimid.o"
"$CC" -O2 -Wall -I"$LP" -I"$ROOT/guest/driver" -c "$LP/pimid_fs.c" -o "$WORK/pimid_fs.o"
"$CC" -O2 -Wall -I"$LP" -I"$ROOT/guest/driver" -c "$LP/pimid_fs_omp.c" -o "$WORK/pimid_fs_omp.o"
"$CC" -O2 -Wall -I"$LP" -I"$ROOT/guest/driver" -c "$LP/pimid_omp.c" -o "$WORK/pimid_omp.o"
"$CC" -O2 -Wall -I"$LP" -I"$ROOT/guest/driver" -c "$LP/pimid_heap.c" -o "$WORK/pimid_heap.o"
rm -f "$OUT/lib/libpimid.a"
ar rcD "$OUT/lib/libpimid.a" "$WORK/libpimid.o" "$WORK/pimid_fs.o" "$WORK/pimid_fs_omp.o" "$WORK/pimid_omp.o" \
    "$WORK/pimid_heap.o"
cp "$LP/libpimid.wrap" "$OUT/lib/"
cp "$LP/libpimid.h" "$ROOT/guest/driver/pimid.h" "$OUT/include/"
"$CC" -O2 -Wall -static -I"$LP" -I"$ROOT/guest/driver" -o "$OUT/bin/pimid-pe-test" "$HERE/src/pimid_pe_test.c" \
    "$OUT/lib/libpimid.a"
"$CC" -O2 -Wall -static -I"$LP" -I"$ROOT/guest/driver" -o "$OUT/bin/pimid-pe-fault" \
    "$HERE/src/pimid_pe_fault.c" "$OUT/lib/libpimid.a"
"$CC" -O2 -Wall -static -I"$ROOT/guest/driver" -o "$OUT/bin/pimid-pe-review" "$HERE/src/pimid_pe_review.c"
"$CC" -O2 -Wall -static -I"$LP" -I"$ROOT/guest/driver" -o "$OUT/bin/pimid-lib-test" "$HERE/src/pimid_lib_test.c" \
    "$OUT/lib/libpimid.a"
# the OpenMP builds: the OpenMP entry points libpimid takes over, the allocation functions (the PE heap,
# pimid_heap.c) and the C library's heap system calls (refused on a PE); libpimid.wrap lists them all
PEWRAP=(@"$LP/libpimid.wrap")
# the serial and MPI builds (a thread continues on a PE): the allocation functions only
HEAPWRAP=(-Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=memalign)
for k in "${KERNELS[@]}"; do
  "$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -fopenmp -o "$OUT/bin/${k}_omp_pe" "$KDIR/$k/${k}_omp.c" \
      "$OUT/lib/libpimid.a" "${PEWRAP[@]}" "${LDSTATIC[@]}"
  "$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -o "$OUT/bin/${k}_pe" "$KDIR/$k/$k.c" \
      "$OUT/lib/libpimid.a" "${HEAPWRAP[@]}" "${LDSTATIC[@]}"
  "$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -I"$MPICH_INC" -DMPICH_SKIP_MPICXX -o "$OUT/bin/${k}_mpi_pe" \
      "$KDIR/$k/${k}_mpi.c" "$WORK/pimid_mpi_fs.o" "$WORK/mpi_static_start.o" "$OUT/lib/libpimid.a" \
      "${MPIWRAP[@]}" "${HEAPWRAP[@]}" "${LDSTATIC[@]}"
done
# (1.13.2) the one-copy transport's microbenchmarks (MPI only): ranks on the host CPUs and on the PEs
"$CXX" "${CXXFLAGS[@]}" -DPIMID_MPI_EVERY_RANK -I"$MPICH_INC" -DMPICH_SKIP_MPICXX -o "$OUT/bin/mpi_micro_mpi" \
    "$KDIR/mpi_micro/mpi_micro_mpi.c" "$WORK/pimid_mpi.o" "$WORK/mpi_static_start.o" "${MPIWRAP[@]}" "${LDSTATIC[@]}"
"$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -I"$MPICH_INC" -DMPICH_SKIP_MPICXX -o "$OUT/bin/mpi_micro_mpi_pe" \
    "$KDIR/mpi_micro/mpi_micro_mpi.c" "$WORK/pimid_mpi_fs.o" "$WORK/mpi_static_start.o" "$OUT/lib/libpimid.a" \
    "${MPIWRAP[@]}" "${HEAPWRAP[@]}" "${LDSTATIC[@]}"
# OpenMP's constructs on the PEs (schedules, sections, single, critical, atomic, and the refused ones), and Rodinia's
# lavaMD (schedule(dynamic)) on the PEs and, for its checksum, on the host
"$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -fopenmp -I"$LP" -o "$OUT/bin/pimid-omp-pe-test" \
    "$HERE/src/pimid_omp_pe_test.c" "$OUT/lib/libpimid.a" "${PEWRAP[@]}" "${LDSTATIC[@]}"
"$CXX" "${CXXFLAGS[@]}" -fopenmp -o "$OUT/bin/lavamd_omp" "$ROOT/benchmarks/rodinia/lavamd/lavamd.c" -lm "${LDSTATIC[@]}"
"$CXX" "${CXXFLAGS[@]}" -DPIMID_FULL_SYSTEM -fopenmp -o "$OUT/bin/lavamd_omp_pe" \
    "$ROOT/benchmarks/rodinia/lavamd/lavamd.c" "$OUT/lib/libpimid.a" "${PEWRAP[@]}" -lm "${LDSTATIC[@]}"
# OpenMP target offload (guest/omptarget): the kernels' target versions, built as C++ like the kernels above with
# the toolchain's clang++ (its clang++.cfg links the PE runtime into each target image), and the shared libraries they load, found through their
# DT_NEEDED entries: the toolchain's runtime directory first, then the build host's. Those of the toolchain are
# stripped of their symbol tables (llvm-strip --strip-unneeded); the host's are copied as they are.
[ -z "$LLVM" ] && [ -x "$ROOT/external/llvm/bin/clang" ] && LLVM="$ROOT/external/llvm"
TARGET_KERNELS=(stream_triad gemv histogram)
LIBS_HOST=()   # pairs: guest path, host file
if [ -n "$LLVM" ]; then
  LLVM="$(cd "$LLVM" && pwd)"
  RTDIR="$LLVM/lib/x86_64-unknown-linux-gnu"
  # (the toolchain names each target region after its source file's name and contents, and -ffile-prefix-map keeps
  # the tree's path out of the programs, so they are the same bytes from any checkout)
  for k in "${TARGET_KERNELS[@]}"; do
    "$LLVM/bin/clang++" -x c++ "${CXXFLAGS[@]}" -ffile-prefix-map="$ROOT"=. -fopenmp \
        -fopenmp-targets=x86_64-pc-linux-gnu -o "$OUT/bin/${k}_target" "$KDIR/$k/${k}_target.c"
  done
  "$LLVM/bin/clang" -O2 -Wall -ffile-prefix-map="$ROOT"=. -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu \
      -o "$OUT/bin/pimid-omptarget-test" "$ROOT/guest/tests/omptarget.c"
  mkdir -p "$WORK/lib"
  needed() { readelf -d "$1" | sed -nE 's/.*\(NEEDED\).*\[(.*)\]/\1/p'; }
  find_lib() {
    local d
    for d in "$RTDIR" /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu; do
      [ -e "$d/$1" ] && { echo "$d/$1"; return; }
    done
    echo "build_initramfs.sh: no $1 for the target programs" >&2; exit 1
  }
  declare -A SEEN=()
  QUEUE=()
  for k in "${TARGET_KERNELS[@]}"; do QUEUE+=($(needed "$OUT/bin/${k}_target")); done
  QUEUE+=($(needed "$OUT/bin/pimid-omptarget-test"))
  while [ ${#QUEUE[@]} -gt 0 ]; do
    n="${QUEUE[0]}"; QUEUE=("${QUEUE[@]:1}")
    [ -n "${SEEN[$n]:-}" ] && continue
    f="$(find_lib "$n")"; SEEN[$n]="$f"
    QUEUE+=($(needed "$f"))
  done
  for n in $(printf '%s\n' "${!SEEN[@]}" | sort); do
    f="${SEEN[$n]}"
    case "$f" in
      "$RTDIR"/*) "$LLVM/bin/llvm-strip" --strip-unneeded -o "$WORK/lib/$n" "$(readlink -f "$f")"
                  LIBS_HOST+=("/usr/lib/x86_64-linux-gnu/$n" "$WORK/lib/$n");;
      *)          LIBS_HOST+=("/lib/x86_64-linux-gnu/$n" "$(readlink -f "$f")");;
    esac
  done
  LIBS_HOST+=("/lib64/ld-linux-x86-64.so.2" "$(readlink -f /lib64/ld-linux-x86-64.so.2)")
  for f in "${TARGET_KERNELS[@]/%/_target}" pimid-omptarget-test; do
    i="$(readelf -l "$OUT/bin/$f" | sed -nE 's/.*Requesting program interpreter: (.*)\]/\1/p')"
    [ "$i" = /lib64/ld-linux-x86-64.so.2 ] || { echo "build_initramfs.sh: $f asks for $i" >&2; exit 1; }
  done
else
  rm -f "$OUT"/bin/*_target "$OUT/bin/pimid-omptarget-test"
  echo "build_initramfs.sh: no OpenMP target toolchain (guest/omptarget/build_llvm.sh); no target programs"
fi
# MPICH (guest/mpich/build_mpich.sh): PIMID's MPI kernels built with its mpicxx (<kernel>_mpich: the sources of the
# _mpi variants, compiled as C++ like them, dynamically linked), and what runs them in the guest: Hydra's mpiexec and
# its proxy in /usr/bin, libmpi.so.12 in /usr/lib/x86_64-linux-gnu, the compiler wrappers mpicc and mpicxx (programs
# are built outside the guest, which has no compiler), and the shared libraries all of them load (MPICH's directory
# first, then the build host's), with those of the target programs.
[ -z "$MPICH" ] && [ -x "$ROOT/external/mpich/bin/mpicxx" ] && MPICH="$ROOT/external/mpich"
MPICH_FILES=()   # pairs: guest path, host file
if [ -n "$MPICH" ]; then
  MPICH="$(cd "$MPICH" && pwd)"
  for k in "${KERNELS[@]}"; do
    "$MPICH/bin/mpicxx" "${CXXFLAGS[@]}" -DPIMID_MPI_EVERY_RANK -DPIMID_MPI_WARMUP -DMPICH_SKIP_MPICXX -o "$OUT/bin/${k}_mpich" \
        "$KDIR/$k/${k}_mpi.c"
    i="$(readelf -l "$OUT/bin/${k}_mpich" | sed -nE 's/.*Requesting program interpreter: (.*)\]/\1/p')"
    [ "$i" = /lib64/ld-linux-x86-64.so.2 ] || { echo "build_initramfs.sh: ${k}_mpich asks for $i" >&2; exit 1; }
  done
  for b in mpiexec.hydra hydra_pmi_proxy; do MPICH_FILES+=("/usr/bin/$b" "$MPICH/bin/$b"); done
  mneeded() { readelf -d "$1" | sed -nE 's/.*\(NEEDED\).*\[(.*)\]/\1/p'; }
  declare -A MSEEN=()
  for ((i = 0; i < ${#LIBS_HOST[@]}; i += 2)); do MSEEN[${LIBS_HOST[i]##*/}]=1; done
  MQ=($(mneeded "$MPICH/bin/mpiexec.hydra") $(mneeded "$MPICH/bin/hydra_pmi_proxy"))
  for k in "${KERNELS[@]}"; do MQ+=($(mneeded "$OUT/bin/${k}_mpich")); done
  while [ ${#MQ[@]} -gt 0 ]; do
    n="${MQ[0]}"; MQ=("${MQ[@]:1}")
    [ -n "${MSEEN[$n]:-}" ] && continue
    MSEEN[$n]=1
    if [ -e "$MPICH/lib/$n" ]; then
      f="$(readlink -f "$MPICH/lib/$n")"; MPICH_FILES+=("/usr/lib/x86_64-linux-gnu/$n" "$f")
    elif [ -e "/lib/x86_64-linux-gnu/$n" ] || [ -e "/usr/lib/x86_64-linux-gnu/$n" ]; then
      f="$(readlink -f "$( [ -e "/lib/x86_64-linux-gnu/$n" ] && echo /lib/x86_64-linux-gnu/$n || echo /usr/lib/x86_64-linux-gnu/$n)")"
      LIBS_HOST+=("/lib/x86_64-linux-gnu/$n" "$f")
    else
      echo "build_initramfs.sh: no $n for MPICH or the _mpich programs" >&2; exit 1
    fi
    MQ+=($(mneeded "$f"))
  done
  [ -n "${MSEEN[ld-linux-x86-64.so.2]:-}" ] && ! printf '%s\n' "${LIBS_HOST[@]}" | grep -qx /lib64/ld-linux-x86-64.so.2 \
    && LIBS_HOST+=("/lib64/ld-linux-x86-64.so.2" "$(readlink -f /lib64/ld-linux-x86-64.so.2)")
else
  rm -f "$OUT"/bin/*_mpich
  echo "build_initramfs.sh: no MPICH (guest/mpich/build_mpich.sh); no _mpich programs"
fi
for t in pimid_run pimid_roi kpeek pimid_fwcopy; do
  "$CC" -O2 -Wall -static -o "$OUT/bin/${t//_/-}" "$HERE/src/$t.c"
done
"$CC" -O2 -Wall -static -o "$OUT/bin/pimid-numa" "$HERE/src/pimid_numa.c"   # the memory nodes and a placement probe
for f in "$OUT"/bin/*; do
  case "$f" in *_target|*/pimid-omptarget-test|*_mpich) continue;; esac
  if readelf -l "$f" | grep -q 'Requesting program interpreter'; then
    echo "build_initramfs.sh: $f is not static" >&2; exit 1
  fi
done

# ---- the cpio list
L="$WORK/cpio.list"
{
  for d in /dev /proc /sys /tmp /root /etc /bin /sbin /usr /usr/bin /usr/sbin /pimid /pimid/bin /pimid-guest; do
    echo "dir $d 0755 0 0"
  done
  if [ ${#LIBS_HOST[@]} -gt 0 ]; then
    for d in /lib /lib/x86_64-linux-gnu /lib64 /usr/lib /usr/lib/x86_64-linux-gnu; do echo "dir $d 0755 0 0"; done
    for ((i = 0; i < ${#LIBS_HOST[@]}; i += 2)); do echo "file ${LIBS_HOST[i]} ${LIBS_HOST[i+1]} 0755 0 0"; done
  fi
  for ((i = 0; i < ${#MPICH_FILES[@]}; i += 2)); do echo "file ${MPICH_FILES[i]} ${MPICH_FILES[i+1]} 0755 0 0"; done
  if [ ${#MPICH_FILES[@]} -gt 0 ]; then   # MPICH's names for its launcher and its library (libmpich: Ubuntu's mpicc)
    for l in mpiexec mpirun; do echo "slink /usr/bin/$l mpiexec.hydra 0777 0 0"; done
    echo "slink /usr/lib/x86_64-linux-gnu/libmpich.so.12 libmpi.so.12 0777 0 0"
  fi
  echo "nod /dev/console 0600 0 0 c 5 1"
  echo "file /init $HERE/init 0755 0 0"
  echo "file /bin/busybox $WORK/busybox 0755 0 0"
  "$WORK/busybox" --list-full | sort | while read -r p; do
    [ "$p" = bin/busybox ] && continue
    echo "slink /$p /bin/busybox 0777 0 0"
  done
  for f in $(cd "$OUT/bin" && ls | sort); do
    echo "file /pimid/bin/$f $OUT/bin/$f 0755 0 0"
  done
} > "$L"
"$WORK/gen_init_cpio" -t "$SOURCE_DATE_EPOCH" "$L" > "$WORK/initramfs.cpio"
gzip -n -9 -c "$WORK/initramfs.cpio" > "$OUT/initramfs.cpio.gz.part"
mv "$OUT/initramfs.cpio.gz.part" "$OUT/initramfs.cpio.gz"   # a running QEMU never sees a half-written image
awk '$1=="dir"||$1=="file"||$1=="slink"||$1=="nod"{print $2}' "$L" | sort > "$OUT/initramfs.files"

{
  echo "image initramfs.cpio.gz sha256 $(sha256sum < "$OUT/initramfs.cpio.gz" | cut -d' ' -f1)"
  echo "linux_tarball_sha256 $LINUX_SHA256 (usr/gen_init_cpio.c)"
  echo "busybox $BBVER tarball_sha256 $BB_SHA256 config_sha256 $(sha256sum < "$OUT/busybox.config" | cut -d' ' -f1)"
  echo "mpi_library_stamp $STAMP (sha256 of the lines: $(printf '%s' "$MPI_SUMS" | tr '\n' ';' | sed 's/;/; /g'))"
  echo "cc $("$CC" --version | head -1)"
  echo "cxx $("$CXX" --version | head -1)"
  echo "ld $(ld --version | head -1)"
  echo "libc $(ldd --version 2>&1 | head -1)"
  echo "mpi_header $MPICH_INC/mpi.h sha256 $(sha256sum < "$MPICH_INC/mpi.h" | cut -d' ' -f1)"
  echo "source_date_epoch $SOURCE_DATE_EPOCH"
  if [ -n "$LLVM" ]; then
    echo "llvm_record_sha256 $(sha256sum < "$LLVM/llvm.record" | cut -d' ' -f1) ($(head -1 "$LLVM/llvm.record"))"
    echo "target_gcc_dir $(dirname "$("$LLVM/bin/clang" --no-default-config -print-libgcc-file-name)") (the device link's)"
    for ((i = 0; i < ${#LIBS_HOST[@]}; i += 2)); do
      echo "file ${LIBS_HOST[i]} sha256 $(sha256sum < "${LIBS_HOST[i+1]}" | cut -d' ' -f1)"
    done
  fi
  if [ -n "$MPICH" ]; then
    echo "mpich_record_sha256 $(sha256sum < "$MPICH/mpich.record" | cut -d' ' -f1) ($(head -1 "$MPICH/mpich.record"))"
    if [ -z "$LLVM" ]; then
      for ((i = 0; i < ${#LIBS_HOST[@]}; i += 2)); do
        echo "file ${LIBS_HOST[i]} sha256 $(sha256sum < "${LIBS_HOST[i+1]}" | cut -d' ' -f1)"
      done
    fi
    for ((i = 0; i < ${#MPICH_FILES[@]}; i += 2)); do
      echo "file ${MPICH_FILES[i]} sha256 $(sha256sum < "${MPICH_FILES[i+1]}" | cut -d' ' -f1)"
    done
  fi
  ( cd "$OUT/bin" && for f in $(ls | sort); do echo "file /pimid/bin/$f sha256 $(sha256sum < "$f" | cut -d' ' -f1)"; done )
  echo "file /bin/busybox sha256 $(sha256sum < "$WORK/busybox" | cut -d' ' -f1)"
  echo "file /init sha256 $(sha256sum < "$HERE/init" | cut -d' ' -f1)"
} > "$OUT/initramfs.record"
cat "$OUT/initramfs.record" | head -3
echo "build_initramfs.sh: wrote $OUT/initramfs.cpio.gz ($(stat -c %s "$OUT/initramfs.cpio.gz") bytes)"
