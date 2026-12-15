#!/bin/sh
# pack.sh <tree> <anyka_ipc> <version> <output>: pack an assembled tree into an mtd7 image.
# Runs on the PC and on the camera and must give the same bytes on both: fixed dates, one thread,
# fixed options. anyka_ipc (6 MB) is taken from its own file, the camera has no RAM for it.
T=$1; ANYKA=$2; VER=$3; OUT=$4
SIZE=5242880; DATE=1767225600
die() { echo "ERROR: $*" >&2; exit 1; }
rm -f "$T/bin/anyka_ipc" "$OUT"
"${MKSQUASHFS:-mksquashfs}" "$T" "$OUT" -p "bin/anyka_ipc f 755 0 0 cat '$ANYKA'" -comp xz -b 131072 -noappend -all-root -no-xattrs \
	-mkfs-time $DATE -all-time $DATE -processors 1 -mem "${MEM:-16M}" -quiet -no-progress >/dev/null || die "mksquashfs"
# mksquashfs fills the last 4 KB block with zeros, the rest of the partition is 0xFF
USED=$(stat -c %s "$OUT")
[ "$USED" -le $((SIZE - 64)) ] || die "image too big: $USED of $((SIZE - 64)) bytes"
LEFT=$((SIZE - USED - 64)); printf '\377' > "$OUT.ff"; n=1
while [ $n -lt 4096 ]; do cat "$OUT.ff" "$OUT.ff" > "$OUT.f2" && mv "$OUT.f2" "$OUT.ff"; n=$((n * 2)); done
while [ $LEFT -ge 4096 ]; do cat "$OUT.ff"; LEFT=$((LEFT - 4096)); done >> "$OUT"
head -c $LEFT "$OUT.ff" >> "$OUT"; rm -f "$OUT.ff"
# The last 64 bytes say which camera the image is for; camweb checks them before an update.
LABEL="LSCFW1 $(cat "$T/share/BUNDLE") $VER "
[ ${#LABEL} -le 64 ] || die "label too long: $LABEL"
printf '%-64s' "$LABEL" >> "$OUT"
[ "$(stat -c %s "$OUT")" = $SIZE ] || die "wrong image size"
echo "$USED of $SIZE bytes used"
