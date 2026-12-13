#!/bin/bash
# Build the mtd7 image from YOUR camera's stock mtd7 dump plus the sources in this repository.
#
#   CROSS=/opt/arm-linux-musleabi-cross/bin/arm-linux-musleabi- build/build.sh stock_mtd7.bin [version]
#
# Needs Linux, squashfs-tools, patch and an ARM musl cross compiler. Writes out/mtd7_<version>.bin
# and out/mtd_update. Nothing on any camera is touched.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
STOCK=${1:?usage: build.sh stock_mtd7.bin [version]}
VER=${2:-$(git -C "$ROOT" rev-parse --short=7 HEAD)}
CROSS=${CROSS:-arm-linux-musleabi-}
PATCH=${PATCH:-patch}          # "busybox patch" works too
SIZE=5242880
# src/snap_hook.c calls functions inside anyka_ipc by absolute address. With any other build of
# anyka_ipc those addresses are wrong and the camera application would crash.
ANYKA_MD5=6fe2b740600139585443d65e6b3ee346
die() { echo "ERROR: $*" >&2; exit 1; }

command -v ${PATCH%% *} unsquashfs mksquashfs >/dev/null || die "patch or squashfs-tools not found"
command -v "${CROSS}gcc" >/dev/null || die "${CROSS}gcc not found, set CROSS"
[ "$(stat -c %s "$STOCK")" = $SIZE ] || die "$STOCK is not a full mtd7 dump ($SIZE bytes)"
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
T=$WORK/usr
unsquashfs -q -d "$T" "$STOCK" >/dev/null 2>&1 || die "$STOCK does not contain a squashfs"
[ "$(md5sum < "$T/bin/anyka_ipc" | cut -c1-32)" = $ANYKA_MD5 ] ||
	die "unsupported firmware version $(cat "$T/share/VERSION" 2>/dev/null): anyka_ipc differs, see README.md"
[ ! -e "$T/lib/libsnap_hook.so" ] || die "this dump is already modified, use a stock one"

# --- our programs
cc() { # output, source, flags...
	local out=$1 src=$2; shift 2
	"${CROSS}gcc" -w "$@" -o "$out" "$ROOT/src/$src"; "${CROSS}strip" "$out"; chmod 755 "$out"
}
cc "$T/bin/camweb"            camweb.c        -O2 -static
cc "$T/bin/button_daemon"     button_daemon.c -Os -static
cc "$T/bin/snapcmd"           snapcmd.c       -O2 -static
cc "$T/local/buttond"         buttond.c       -O2 -static -no-pie
cc "$T/local/mdnsd"           mdnsd.c         -O2 -static -no-pie
cc "$T/local/onvifd"          onvifd.c        -O2 -static -no-pie -lpthread
cc "$T/local/mqttpub"         mqttpub.c       -Os -static -no-pie
cc "$T/local/sendsock"        sendsock.c      -O2 -static
cc "$T/local/snap_send"       snap_send.c     -Os -static -no-pie
cc "$T/local/mtd_update"      mtd_update.c    -O2 -static -no-pie
cc "$T/lib/libsnap_hook.so"   snap_hook.c     -shared -fPIC -O2 -DTALK_AUDIO -lpthread
# musl renames time(), stat() and others to *_time64. uClibc has no such symbols and the first call
# would silently kill a thread of the camera application.
"${CROSS}readelf" -W --dyn-syms "$T/lib/libsnap_hook.so" | grep -E 'UND +[^ ]*time64' && die "snap_hook.c uses a function that does not exist on the camera"
ln -s /lib/libc.so.0 "$T/lib/libc.so"         # the hook is linked against musl, runs on uClibc

# --- vendor scripts and settings
for p in main.sh service.sh ethernet.sh anyka_ipc.sh; do
	$PATCH "$T/sbin/$p" "$ROOT/build/patches/$p.patch"
done
$PATCH "$T/local/_ht_hw_settings.ini" "$ROOT/build/patches/_ht_hw_settings.ini.patch"
[ -z "$(find "$T" -name "*.orig" -o -name "*.rej")" ] || die "a patch did not apply cleanly"
sed -i -e 's/\r$//' -e 's/^has_config_wifi = 0/has_config_wifi = 1/' \
	-e 's/^vision_mode = 0/vision_mode = 1/' -e 's/^ir_mode = 0/ir_mode = 1/' "$T/local/_ht_sw_settings.ini"

# --- our files; the WebUI is served from /etc/config/www, share/www is camweb's fallback
cp "$ROOT"/rootfs/local/* "$T/local/"
chmod 755 "$T"/local/*.sh
mkdir -p "$T/local/www"; cp "$ROOT/rootfs/www/index.html" "$T/local/www/"
ln -s ../local/www "$T/share/www"

# --- room for the above: cloud voice prompts and drivers this camera does not use
cd "$T/share"
rm -f 8k16_cn_factory_speaker_test_voice.mp3 8k16_cn_uuid_*.mp3 8k16_cn_wificfg_ap_*.mp3 setup_uuid.mp3 \
	begin_upgrade.mp3 Your_camera_*.mp3 sdcard_*.mp3 8k16_siren.mp3
cp "$ROOT"/rootfs/share/*.mp3 .
for f in 8k16_cn_factory_enter_factory_mode 8k16_cn_hutong_wait_for_setup 8k16_cn_wificfg_connect_ap_success \
	dingdong hutong_sound1 hutong_sound2; do cp cink_cink.mp3 $f.mp3; done
ln -s ding_ding_ding.mp3 8k16_siren.mp3
rm -f "$T"/modules/{ak_eth,ak_motor,ak_tsensor}.ko
cd "$ROOT"

for s in "$T"/sbin/{main,service,ethernet,anyka_ipc}.sh "$T"/local/*.sh; do sh -n "$s" || die "syntax error in $s"; done
echo "$VER" > "$T/local/fw_version"

# --- image
mksquashfs "$T" "$WORK/img" -comp xz -b 131072 -noappend -all-root -quiet -no-progress >/dev/null
USED=$(stat -c %s "$WORK/img")
[ "$USED" -le $((SIZE - 64)) ] || die "image too big: $USED of $((SIZE - 64)) bytes"
# The last 64 bytes say which camera the image is for; camweb checks them before an update.
LABEL="LSCFW1 $(cat "$T/share/BUNDLE") $VER "
[ ${#LABEL} -le 64 ] || die "label too long: $LABEL"
{ head -c $((SIZE - USED - 64)) /dev/zero | tr '\000' '\377'; printf '%-64s' "$LABEL"; } >> "$WORK/img"
[ "$(stat -c %s "$WORK/img")" = $SIZE ] || die "wrong image size"
unsquashfs -q -d "$WORK/check" "$WORK/img" >/dev/null
diff -r --no-dereference "$T" "$WORK/check" || die "the image does not unpack to what was packed"
mkdir -p out
cp "$WORK/img" "out/mtd7_$VER.bin"; cp "$T/local/mtd_update" out/mtd_update
echo "out/mtd7_$VER.bin: $USED of $SIZE bytes used, md5 $(md5sum < "out/mtd7_$VER.bin" | cut -c1-32)"
