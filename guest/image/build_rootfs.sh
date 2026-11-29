#!/usr/bin/env bash
# build_rootfs.sh -- builds a larger guest root image for PIMID's system mode:
# the small image (build_initramfs.sh) plus one or more layers, each made by a
# recipe in guest/image/recipes/<name>.sh. Needs no root.
#
# Usage: guest/image/build_rootfs.sh --out DIR [--base FILE] [--jobs N] RECIPE...
#   --out DIR     output folder: DIR/<recipes joined by '+'>.cpio.gz, its file
#                 list (.files) and record (.record)
#   --base FILE   the small image (default: guest/out/initramfs.cpio.gz)
#   --jobs N      parallel build jobs (default 8)
#   RECIPE        a file name in guest/image/recipes without .sh (e.g. redis)
#
# The image is the base cpio followed by one gzip'd newc cpio per recipe; the
# kernel unpacks concatenated archives in order, so a layer adds files to the
# base (and a later file of the same path replaces an earlier one). Use it with
# `pimid-guest run --initrd DIR/<name>.cpio.gz` or os_config.initrd.
#
# A recipe is a bash file that defines:
#   RECIPE_SOURCES   lines "URL SHA256" of the source tarballs it needs (the
#                    script downloads them into DIR/src and checks them)
#   recipe_build SRC ROOT
#                    builds from the tarballs in SRC and installs into the
#                    staging root ROOT (paths as the guest sees them). Programs
#                    should be static: the base image has no dynamic loader. A
#                    recipe that copies a loader and libraries into ROOT makes
#                    dynamic programs possible; it records every file it copies.
# Every file of a layer gets the time stamp SOURCE_DATE_EPOCH and owner 0:0.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT=""; BASE="$ROOT/guest/out/initramfs.cpio.gz"; JOBS=8; RECIPES=()
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2;;
    --base) BASE="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    -h|--help) sed -n '2,29p' "$0"; exit 0;;
    -*) echo "build_rootfs.sh: unknown option $1" >&2; exit 2;;
    *) RECIPES+=("$1"); shift;;
  esac
done
[ -n "$OUT" ] || { echo "build_rootfs.sh: --out DIR is required" >&2; exit 2; }
[ ${#RECIPES[@]} -gt 0 ] || { echo "build_rootfs.sh: name at least one recipe ($(cd "$HERE/recipes" && ls *.sh | sed 's/\.sh$//' | tr '\n' ' '))" >&2; exit 2; }
[ -f "$BASE" ] || { echo "build_rootfs.sh: base image $BASE does not exist (guest/image/build_initramfs.sh builds it)" >&2; exit 1; }
mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
export LC_ALL=C TZ=UTC JOBS
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1717027200}"
NAME="$(IFS=+; echo "${RECIPES[*]}")"
WORK="$OUT/$NAME.build"; rm -rf "$WORK"; mkdir -p "$WORK" "$OUT/src"

# gen_init_cpio: the copy build_initramfs.sh left next to the base, else build it from the kernel tarball there
GIC="$(dirname "$BASE")/imgbuild/gen_init_cpio"
if [ ! -x "$GIC" ]; then
  LT="$(dirname "$BASE")/src/linux-6.8.12.tar.xz"
  [ -f "$LT" ] || { echo "build_rootfs.sh: no gen_init_cpio next to the base image and no $LT" >&2; exit 1; }
  tar -xJf "$LT" -C "$WORK" linux-6.8.12/usr/gen_init_cpio.c
  "${CC:-gcc}" -O2 -o "$WORK/gen_init_cpio" "$WORK/linux-6.8.12/usr/gen_init_cpio.c"
  GIC="$WORK/gen_init_cpio"
fi

cp "$BASE" "$WORK/image.cpio.gz"
BASEFILES="${BASE%.cpio.gz}.files"
[ -f "$BASEFILES" ] && cp "$BASEFILES" "$WORK/files" || : > "$WORK/files"
{
  echo "base $(basename "$BASE") sha256 $(sha256sum < "$BASE" | cut -d' ' -f1)"
  echo "source_date_epoch $SOURCE_DATE_EPOCH"
  echo "cc $(${CC:-gcc} --version | head -1)"
} > "$WORK/record"

for r in "${RECIPES[@]}"; do
  RF="$HERE/recipes/$r.sh"
  [ -f "$RF" ] || { echo "build_rootfs.sh: no recipe $RF" >&2; exit 2; }
  unset RECIPE_SOURCES; unset -f recipe_build 2>/dev/null || true
  # shellcheck disable=SC1090
  source "$RF"
  while read -r url sum; do
    [ -n "$url" ] || continue
    f="$OUT/src/${url##*/}"
    [ -f "$f" ] || { curl -fsSL -o "$f.part" "$url" && mv "$f.part" "$f"; }
    got="$(sha256sum "$f" | cut -d' ' -f1)"
    [ "$got" = "$sum" ] || { echo "build_rootfs.sh: $f has SHA-256 $got, not $sum" >&2; exit 1; }
    echo "recipe $r source ${url##*/} sha256 $sum" >> "$WORK/record"
  done <<< "${RECIPE_SOURCES:-}"
  STAGE="$WORK/$r.root"; mkdir -p "$STAGE"
  ( cd "$WORK" && recipe_build "$OUT/src" "$STAGE" )
  # the layer's cpio list: directories, then files and symbolic links, in name order
  L="$WORK/$r.list"
  ( cd "$STAGE"
    find . -mindepth 1 -type d | sort | while read -r d; do echo "dir ${d#.} 0755 0 0"; done
    find . -mindepth 1 \( -type f -o -type l \) | sort | while read -r f; do
      if [ -L "$f" ]; then echo "slink ${f#.} $(readlink "$f") 0777 0 0"
      else m=$( [ -x "$f" ] && echo 0755 || echo 0644 ); echo "file ${f#.} $STAGE/${f#./} $m 0 0"; fi
    done ) > "$L"
  "$GIC" -t "$SOURCE_DATE_EPOCH" "$L" | gzip -n -9 >> "$WORK/image.cpio.gz"
  awk '{print $2}' "$L" >> "$WORK/files"
  ( cd "$STAGE" && find . -type f | sort | while read -r f; do echo "recipe $r file ${f#.} sha256 $(sha256sum < "$f" | cut -d' ' -f1)"; done ) >> "$WORK/record"
done

mv "$WORK/image.cpio.gz" "$OUT/$NAME.cpio.gz"
sort -u "$WORK/files" > "$OUT/$NAME.files"
echo "image $NAME.cpio.gz sha256 $(sha256sum < "$OUT/$NAME.cpio.gz" | cut -d' ' -f1)" | cat - "$WORK/record" > "$OUT/$NAME.record"
echo "build_rootfs.sh: wrote $OUT/$NAME.cpio.gz ($(stat -c %s "$OUT/$NAME.cpio.gz") bytes)"
