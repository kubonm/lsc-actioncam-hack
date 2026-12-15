#!/bin/sh
# build_on_camera.sh <card> <original mtd7> <output>: make the firmware on the camera, from its own
# original one (the backup on the card) and our files (<card>/kit). The card needs no vendor software this way.
#
# The steps are the same scripts the PC build uses, and they give the same bytes. The result is
# accepted only if its md5 is in kit/expected.txt, where the values of the released images are. So
# a defective card, too little memory or an unknown original firmware cannot produce a bad image.
SD=$1; STOCK=$2; OUT=$3; KIT=$SD/kit; W=/tmp/build
say() { echo "[build] $*"; }
fail() { say "ERROR: $*"; rm -rf "$W" "$OUT" "$SD/build"; exit 1; }
[ -f "$KIT/assemble.sh" ] && [ -f "$KIT/expected.txt" ] || fail "no kit on the card"
[ -f "$STOCK" ] || fail "no backup of the original firmware"
rm -rf "$W" "$SD/build" "$OUT"; mkdir -p "$W" "$SD/build" || fail "card not writable"
VER=$(cat "$KIT/usr/local/fw_version")

# The vendor application needs RAM we need. Put a sleeping script in its place (RAM only, gone
# after a restart), so that its supervisor does not start it again.
if [ -z "$TEST" ] && pidof anyka_ipc >/dev/null; then
	printf '#!/bin/sh\nwhile true; do sleep 3600; done\n' > /tmp/anyka_stub; chmod 755 /tmp/anyka_stub
	mount --bind /tmp/anyka_stub /usr/bin/anyka_ipc && killall -9 anyka_ipc; sleep 3
fi
FREE=$(sed -n 's/^MemAvailable: *\([0-9]*\) kB/\1/p' /proc/meminfo)
say "version $VER, free memory $FREE kB"
[ "$FREE" -ge 20000 ] || fail "not enough free memory"

say "unpacking the original firmware"
"$KIT/tools/unsquashfs" -q -n -excludes -d "$W/t" "$STOCK" bin/anyka_ipc >"$W/log" 2>&1 || { tail -3 "$W/log"; fail "unpacking"; }
"$KIT/tools/unsquashfs" -cat "$STOCK" bin/anyka_ipc > "$SD/build/anyka_ipc" 2>"$W/log" || { tail -3 "$W/log"; fail "unpacking the application"; }
ln -s "$SD/build/anyka_ipc" "$W/t/bin/anyka_ipc" || fail "link"
sh "$KIT/assemble.sh" "$W/t" "$KIT" || fail "assembling"
say "packing, this takes some minutes"
MKSQUASHFS="$KIT/tools/mksquashfs" sh "$KIT/pack.sh" "$W/t" "$SD/build/anyka_ipc" "$VER" "$OUT" || fail "packing"
sync
MD5=$(md5sum < "$OUT" | cut -c1-32)
grep -q "^$MD5 " "$KIT/expected.txt" || fail "the result $MD5 is not the released image"
say "done, $MD5 is the released image for $(sed -n "s/^$MD5 //p" "$KIT/expected.txt")"
rm -rf "$W" "$SD/build"
exit 0
