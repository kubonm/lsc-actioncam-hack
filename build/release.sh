#!/bin/bash
# Everything a release needs, from one original mtd7 of each supported vendor version:
#   CROSS=... CAMTOOLS=<folder with ARM mksquashfs and unsquashfs> build/release.sh <version> <stock mtd7>...
# Writes out/mtd7_<version>.bin (from the first dump), out/mtd_update and out/kit/, our part for
# the card that builds the firmware on the camera. Then: firmware/package.py.
# The ARM tools are squashfs-tools 4.6.1 with liblzma 5.4.x, static, only xz.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); VER=$1; shift
rm -rf "$ROOT/out/kit"; mkdir -p "$ROOT/out"; FIRST=; EXP=$(mktemp)
for s in "$@"; do
	bash "$ROOT/build/build.sh" "$s" "$VER"
	b=$(unsquashfs -cat "$s" share/VERSION)
	echo "$(md5sum < "$ROOT/out/mtd7_$VER.bin" | cut -c1-32) $b" >> "$EXP"
	[ -n "$FIRST" ] || { FIRST=$ROOT/out/first.bin; mv "$ROOT/out/mtd7_$VER.bin" "$FIRST"; }
done
mv "$FIRST" "$ROOT/out/mtd7_$VER.bin"
bash "$ROOT/build/kit.sh" "$ROOT/out/kit" "$VER"
mkdir "$ROOT/out/kit/tools"; cp "$CAMTOOLS/mksquashfs" "$CAMTOOLS/unsquashfs" "$ROOT/out/kit/tools/"
mv "$EXP" "$ROOT/out/kit/expected.txt"; chmod 644 "$ROOT/out/kit/expected.txt"; cat "$ROOT/out/kit/expected.txt"
