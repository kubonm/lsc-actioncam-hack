#!/bin/bash
# Build the mtd7 image from YOUR camera's stock mtd7 dump plus the sources in this repository.
#
#   CROSS=/opt/arm-linux-musleabi-cross/bin/arm-linux-musleabi- build/build.sh stock_mtd7.bin [version]
#
# Needs Linux, squashfs-tools, a C compiler and an ARM musl cross compiler. Writes
# out/mtd7_<version>.bin and out/mtd_update. Nothing on any camera is touched.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
STOCK=${1:?usage: build.sh stock_mtd7.bin [version]}
VER=${2:-$(git -C "$ROOT" rev-parse --short=7 HEAD)}
SIZE=5242880
die() { echo "ERROR: $*" >&2; exit 1; }

export MKSQUASHFS=${MKSQUASHFS:-mksquashfs}; UNSQUASHFS=${UNSQUASHFS:-unsquashfs}
command -v "$MKSQUASHFS" "$UNSQUASHFS" >/dev/null || die "squashfs-tools not found"
[ "$(stat -c %s "$STOCK")" = $SIZE ] || die "$STOCK is not a full mtd7 dump ($SIZE bytes)"
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
T=$WORK/usr
"$UNSQUASHFS" -q -d "$T" "$STOCK" >/dev/null 2>&1 || die "$STOCK does not contain a squashfs"
bash "$ROOT/build/kit.sh" "$WORK/kit" "$VER"
"${HOSTCC:-cc}" -w -O2 -o "$WORK/uapply" "$ROOT/src/uapply.c"
UAPPLY=$WORK/uapply sh "$WORK/kit/assemble.sh" "$T" "$WORK/kit"

cp "$T/bin/anyka_ipc" "$WORK/anyka_ipc"
USED=$(sh "$ROOT/build/pack.sh" "$T" "$WORK/anyka_ipc" "$VER" "$WORK/img")
cp "$WORK/anyka_ipc" "$T/bin/anyka_ipc"
"$UNSQUASHFS" -q -d "$WORK/check" "$WORK/img" >/dev/null
diff -r --no-dereference "$T" "$WORK/check" || die "the image does not unpack to what was packed"
mkdir -p "$ROOT/out"
cp "$WORK/img" "$ROOT/out/mtd7_$VER.bin"; cp "$T/local/mtd_update" "$ROOT/out/mtd_update"
echo "out/mtd7_$VER.bin: $USED, md5 $(md5sum < "$ROOT/out/mtd7_$VER.bin" | cut -c1-32)"
