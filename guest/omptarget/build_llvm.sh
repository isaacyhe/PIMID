#!/usr/bin/env bash
# build_llvm.sh -- builds the toolchain for OpenMP target offload to PIMID's PE device in OS mode, without root:
# clang and lld 20.1.8, and the OpenMP runtimes (libomp; libomptarget with the pimid plugin, and no other plugin),
# from the LLVM release tarball, plus the PE runtime (pimid_omp_pe.o) that every target image links.
# The source carries the patches in guest/omptarget/patches/ (patch -p1, in name order):
#   0001  clang names each target region after a hash of its source file's name and contents, not after the file's
#         device and inode numbers, so a target program is the same bytes from any copy of its sources
#
# Usage: guest/omptarget/build_llvm.sh [options]
#   --prefix DIR     install directory (default: external/llvm, where guest/image/build_initramfs.sh looks)
#   --src FILE       llvm-project-20.1.8.src.tar.xz (SHA-256 checked; downloaded into the build directory when not given)
#   --work DIR       build directory (default: a new directory under ${TMPDIR:-/tmp}, removed at the end); the
#                    build runs through the link /tmp/pimid-llvm-20.1.8 to it, one build at a time per host, and
#                    installs there before the copy to PREFIX, so the installed files are the same bytes whatever
#                    the build directory and PREFIX are
#   --jobs N         parallel jobs (default 8)
#   --keep-work      keep the build directory
#
# What is installed (PREFIX):
#   bin/clang, clang++, clang-linker-wrapper, clang-offload-packager, ld.lld, llvm-* tools of a toolchain
#   bin/clang.cfg, bin/clang++.cfg   the defaults of every compile with this clang (below)
#   lib/x86_64-unknown-linux-gnu/    libomp.so, libomptarget.so (with the pimid plugin), and an empty
#                                    libomptarget.devicertl.a (the GPU device library clang links by default)
#   lib/pimid/pimid_omp_pe.o         the PE runtime (guest/omptarget/pe), linked into each target image
#   llvm.record                      the sources, options, host toolchain and the SHA-256 of what a guest image takes
#
# clang.cfg holds:
#   --gcc-install-dir=DIR            the C and C++ runtime of the host's g++ (the GCC directory clang would pick by
#                                    itself can be a newer one without C++ headers, as on Ubuntu 24.04 with gcc-14's
#                                    libraries installed);
#   -Xopenmp-target=x86_64-pc-linux-gnu -march=x86-64
#                                    target images for the baseline x86-64 instruction set (without it the device
#                                    link compiles for -march=native, the build host's processor);
#   -Xoffload-linker-x86_64-pc-linux-gnu <CFGDIR>/../lib/pimid/pimid_omp_pe.o
#                                    the PE runtime in every x86-64 target image.
# So `clang -fopenmp -fopenmp-targets=x86_64-pc-linux-gnu prog.c` builds a program whose target regions run on the
# PEs in OS mode (and on the host where there is no PE device).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
VER=20.1.8
URL=https://github.com/llvm/llvm-project/releases/download/llvmorg-$VER/llvm-project-$VER.src.tar.xz
SHA=6898f963c8e938981e6c4a302e83ec5beb4630147c7311183cf61069af16333d

PREFIX="$ROOT/external/llvm"; SRC=""; WORK=""; JOBS=8; KEEP=0
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2;;
    --src) SRC="$2"; shift 2;;
    --work) WORK="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    --keep-work) KEEP=1; shift;;
    -h|--help) sed -n '2,35p' "$0"; exit 0;;
    *) echo "build_llvm.sh: unknown option $1" >&2; exit 2;;
  esac
done
for t in cmake ninja g++ gcc python3 patch; do
  command -v "$t" >/dev/null || { echo "build_llvm.sh: $t is missing" >&2; exit 1; }
done
mkdir -p "$PREFIX"; PREFIX="$(cd "$PREFIX" && pwd)"
export LC_ALL=C TZ=UTC
if [ -z "$WORK" ]; then WORK="$(mktemp -d "${TMPDIR:-/tmp}/pimid_llvm.XXXXXX")"; else mkdir -p "$WORK"; fi
WORK="$(cd "$WORK" && pwd)"
[ "$KEEP" = 1 ] || trap 'rm -rf "$WORK"' EXIT
# The build runs at one fixed path, LINK, a link to WORK, and installs into LINK/install; PREFIX gets a copy. CMake
# gives each library a build-tree RUNPATH (paths of the build directory) and the install step rewrites it in place to
# $ORIGIN, keeping the old string's length in the dynamic section, so a build at another path, or an install into
# another directory, would give libomptarget.so other bytes. One build at a time per host.
LINK="/tmp/pimid-llvm-$VER"
exec 9>"$LINK.lock"
flock 9
if [ -e "$LINK" ] && [ ! -L "$LINK" ]; then echo "build_llvm.sh: $LINK exists and is not a link" >&2; exit 1; fi
ln -sfn "$WORK" "$LINK"
[ "$KEEP" = 1 ] && trap 'rm -f "$LINK"' EXIT || trap 'rm -f "$LINK"; rm -rf "$WORK"' EXIT
if [ -z "$SRC" ]; then
  SRC="$WORK/llvm-project-$VER.src.tar.xz"
  curl -fsSL -o "$SRC" "$URL"
fi
got="$(sha256sum "$SRC" | cut -d' ' -f1)"
[ "$got" = "$SHA" ] || { echo "build_llvm.sh: $SRC has SHA-256 $got, not $SHA" >&2; exit 1; }

# the C and C++ runtime clang uses: the host g++'s own
GCCDIR="$(dirname "$(g++ -print-libgcc-file-name)")"
[ -d "$GCCDIR" ] || { echo "build_llvm.sh: no GCC directory ($GCCDIR)" >&2; exit 1; }

echo "build_llvm.sh: LLVM $VER into $PREFIX (build in $WORK through $LINK, $JOBS jobs, GCC runtime $GCCDIR)"
tar -xJf "$SRC" -C "$WORK"
S="$LINK/llvm-project-$VER.src"
PATCHES=("$HERE"/patches/*.patch)
for p in "${PATCHES[@]}"; do
  patch -d "$S" -p1 --forward --batch --no-backup-if-mismatch < "$p" > "$WORK/patch.log" 2>&1 \
    || { cat "$WORK/patch.log"; echo "build_llvm.sh: ${p##*/} does not apply" >&2; exit 1; }
  echo "build_llvm.sh: applied ${p##*/}"
done
P="$S/offload/plugins-nextgen/pimid"
mkdir -p "$P/src"
cp "$HERE/plugin/CMakeLists.txt" "$P/"
cp "$HERE/plugin/src/rtl.cpp" "$P/src/"
cp "$ROOT/guest/libpimid/libpimid.c" "$ROOT/guest/libpimid/libpimid.h" "$ROOT/guest/libpimid/pimid_omp.h" "$ROOT/guest/driver/pimid.h" \
   "$HERE/pe/pimid_omp_pe.h" "$P/src/"

B="$LINK/build"; I="$LINK/install"
cmake -G Ninja -S "$S/llvm" -B "$B" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$I" \
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
  -DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_ENABLE_RUNTIMES="openmp;offload" \
  -DLLVM_TARGETS_TO_BUILD=X86 -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INSTALL_TOOLCHAIN_ONLY=ON \
  -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
  -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF -DCLANG_ENABLE_ARCMT=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
  -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF \
  -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_PARALLEL_LINK_JOBS=4 \
  -DLLVM_USE_RELATIVE_PATHS_IN_FILES=ON -DCLANG_DEFAULT_LINKER=lld \
  -DLIBOMPTARGET_PLUGINS_TO_BUILD=pimid -DLIBOMPTARGET_BUILD_DEVICERTL_BCLIB=OFF \
  -DLIBOMP_ARCHER_SUPPORT=OFF -DLIBOMP_OMPD_SUPPORT=OFF \
  -DRUNTIMES_CMAKE_ARGS="-DCMAKE_C_FLAGS=--gcc-install-dir=$GCCDIR;-DCMAKE_CXX_FLAGS=--gcc-install-dir=$GCCDIR" \
  > "$WORK/cmake.log" 2>&1 || { tail -40 "$WORK/cmake.log"; exit 1; }
ninja -C "$B" -j "$JOBS" > "$WORK/ninja.log" 2>&1 || { grep -a -A14 "FAILED\|error:" "$WORK/ninja.log" | head -80; exit 1; }
rm -rf "$I"
ninja -C "$B" install > "$WORK/install.log" 2>&1 || { tail -40 "$WORK/install.log"; exit 1; }
rm -rf "$PREFIX"; mkdir -p "$PREFIX"
cp -a "$I/." "$PREFIX/"

RT="$PREFIX/lib/x86_64-unknown-linux-gnu"
# clang adds -lomptarget.devicertl (the GPU device library) to every offload link; this toolchain builds no GPU
# target, so the library is an empty archive
"$PREFIX/bin/llvm-ar" rcs "$RT/libomptarget.devicertl.a"

# the defaults of every compile with this clang
for d in clang clang++; do
  cat > "$PREFIX/bin/$d.cfg" <<EOF
# PIMID: OpenMP target offload to the PE device (guest/omptarget/build_llvm.sh)
--gcc-install-dir=$GCCDIR
-Xopenmp-target=x86_64-pc-linux-gnu -march=x86-64
-Xoffload-linker-x86_64-pc-linux-gnu <CFGDIR>/../lib/pimid/pimid_omp_pe.o
EOF
done

# the PE runtime, linked into every target image
mkdir -p "$PREFIX/lib/pimid"
PEFLAGS=(-O2 -fPIC -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -I"$HERE/pe")
"$PREFIX/bin/clang" --no-default-config "${PEFLAGS[@]}" -ffile-prefix-map="$ROOT"=. -c "$HERE/pe/pimid_omp_pe.c" \
    -o "$WORK/pimid_omp_pe_c.o"
"$PREFIX/bin/clang" --no-default-config -ffile-prefix-map="$ROOT"=. -c "$HERE/pe/pimid_omp_pe_invoke.S" \
    -o "$WORK/pimid_omp_pe_invoke.o"
"$PREFIX/bin/ld.lld" -r -o "$PREFIX/lib/pimid/pimid_omp_pe.o" "$WORK/pimid_omp_pe_c.o" "$WORK/pimid_omp_pe_invoke.o"
cp "$HERE/pe/pimid_omp_pe.h" "$PREFIX/lib/pimid/"

# no path of this build, of the tree or of PREFIX in what is installed (the link's fixed path is only reported)
while IFS= read -r -d '' f; do
  for p in "$WORK" "$ROOT" "$PREFIX"; do
    if grep -a -q -F "$p" "$f"; then echo "build_llvm.sh: ${f#$PREFIX/} holds the path $p" >&2; exit 1; fi
  done
  if grep -a -q -F "$LINK" "$f"; then echo "build_llvm.sh: note: ${f#$PREFIX/} holds the build's fixed path $LINK"; fi
done < <(find "$PREFIX" -type f -print0)

{
  echo "llvm $VER tarball_sha256 $SHA"
  for p in "${PATCHES[@]}"; do echo "patch ${p##*/} sha256 $(sha256sum < "$p" | cut -d' ' -f1)"; done
  echo "plugins pimid"
  echo "gcc_install_dir $GCCDIR"
  echo "host_cc $(gcc --version | head -1)"
  echo "host_cxx $(g++ --version | head -1)"
  echo "host_ld $(ld --version | head -1)"
  echo "host_libc $(ldd --version 2>&1 | head -1)"
  echo "cmake $(cmake --version | head -1)"
  echo "ninja $(ninja --version)"
  for f in "$PREFIX/bin/clang-$(echo $VER | cut -d. -f1)" "$PREFIX/bin/lld" "$PREFIX/bin/clang-linker-wrapper" \
           "$RT/libomp.so" "$RT/libomptarget.so.$(echo $VER | cut -d. -f1,2)" "$PREFIX/lib/pimid/pimid_omp_pe.o"; do
    [ -e "$f" ] && echo "file ${f#$PREFIX/} sha256 $(sha256sum < "$f" | cut -d' ' -f1)"
  done
} > "$PREFIX/llvm.record"
cat "$PREFIX/llvm.record"
echo "build_llvm.sh: installed $(du -sh "$PREFIX" | cut -f1) in $PREFIX"
