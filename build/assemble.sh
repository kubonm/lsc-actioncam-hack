#!/bin/sh
# assemble.sh <tree> <kit>: turn the unpacked original mtd7 in <tree> into our firmware.
# Runs on the PC (build.sh) and, with nothing but BusyBox, on the camera. Both must give the same
# result, so no dates, no randomness and nothing that depends on the machine.
T=$1; K=$2
die() { echo "ERROR: $*" >&2; exit 1; }
patch_file() { "${UAPPLY:-$K/uapply}" "$T/$1" "$K/patches/$2" || die "patch $2"; }

case $(md5sum < "$T/bin/anyka_ipc" | cut -c1-32) in
	6fe2b740600139585443d65e6b3ee346) BASE=6.2802.61.133;;   # article 3215672.2
	92b653912e9c6c8819d040bdee2f13fd) BASE=6.2802.78.158;;   # article 3215672.3
	*) die "unsupported firmware version $(cat "$T/share/VERSION" 2>/dev/null): anyka_ipc differs, see README.md";;
esac
[ ! -e "$T/lib/libsnap_hook.so" ] || die "this mtd7 is already modified, use the original one"
echo "vendor version $BASE"

# --- vendor scripts and settings
for s in main.sh service.sh ethernet.sh; do patch_file "sbin/$s" "$BASE/$s.patch"; done
patch_file sbin/anyka_ipc.sh common/anyka_ipc.sh.patch
patch_file local/_ht_hw_settings.ini common/_ht_hw_settings.ini.patch
CR=$(printf '\r')
sed -e "s/$CR\$//" -e 's/^has_config_wifi = 0/has_config_wifi = 1/' -e 's/^vision_mode = 0/vision_mode = 1/' \
	-e 's/^ir_mode = 0/ir_mode = 1/' "$T/local/_ht_sw_settings.ini" > "$T/sw.tmp" &&
	cat "$T/sw.tmp" > "$T/local/_ht_sw_settings.ini" && rm "$T/sw.tmp" || die "settings"

# --- room for our files: cloud voice prompts and drivers this camera does not use
( cd "$T/share" && rm -f 8k16_cn_factory_speaker_test_voice.mp3 8k16_cn_uuid_*.mp3 8k16_cn_wificfg_ap_*.mp3 setup_uuid.mp3 \
	begin_upgrade.mp3 Your_camera_*.mp3 sdcard_*.mp3 8k16_siren.mp3 ) || die "share"
rm -f "$T/modules/ak_eth.ko" "$T/modules/ak_motor.ko" "$T/modules/ak_tsensor.ko" "$T/modules/gx18b20.ko"

# --- our files
cp -r "$K/usr/." "$T/" || die "copy"
# an SD card knows no file modes: set them by name
chmod 755 "$T/local/www" || die "modes"
( cd "$K/usr" && find . -type f ) | while read -r f; do
	case $f in
		./bin/*|*.sh|./local/buttond|./local/mdnsd|./local/onvifd|./local/mqttpub|./local/sendsock|./local/snap_send|./local/mtd_update|./local/wget) m=755;;
		*) m=644;;
	esac
	chmod $m "$T/$f"
done
cp "$K/hook/$BASE.so" "$T/lib/libsnap_hook.so" && chmod 755 "$T/lib/libsnap_hook.so" || die "hook"
ln -s /lib/libc.so.0 "$T/lib/libc.so"         # the hook is linked against musl, runs on uClibc
ln -s ../local/www "$T/share/www"
for f in 8k16_cn_factory_enter_factory_mode 8k16_cn_hutong_wait_for_setup 8k16_cn_wificfg_connect_ap_success \
	dingdong hutong_sound1 hutong_sound2; do cp "$T/share/cink_cink.mp3" "$T/share/$f.mp3" || die "sounds"; done
ln -s ding_ding_ding.mp3 "$T/share/8k16_siren.mp3"

for s in "$T"/sbin/main.sh "$T"/sbin/service.sh "$T"/sbin/ethernet.sh "$T"/sbin/anyka_ipc.sh "$T"/local/*.sh; do
	sh -n "$s" || die "syntax error in $s"
done
exit 0
