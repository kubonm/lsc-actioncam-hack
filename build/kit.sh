#!/bin/bash
# Compile everything of ours into one folder, the kit. It contains no vendor software; together
# with the original mtd7 of a camera, build/assemble.sh turns it into the firmware, on a PC or on
# the camera itself.
#   CROSS=.../arm-linux-musleabi- build/kit.sh <folder> <version>
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
K=${1:?usage: kit.sh folder version}; VER=${2:?usage: kit.sh folder version}
CROSS=${CROSS:-arm-linux-musleabi-}
die() { echo "ERROR: $*" >&2; exit 1; }
command -v "${CROSS}gcc" >/dev/null || die "${CROSS}gcc not found, set CROSS"
# The vendor kernel answers musl's clock_gettime64 for CLOCK_MONOTONIC with success and no time.
if grep -nE '\bclock_gettime\(' "$ROOT"/src/*.c | grep -v 'Not clock_gettime'; then die "clock_gettime() does not work on the camera, see uptime_s() in mqttpub.c"; fi
rm -rf "$K"; mkdir -p "$K"/usr/{bin,lib,local/www,share} "$K"/hook

cc() { # output, source, flags...
	local out=$K/$1 src=$2; shift 2
	"${CROSS}gcc" -w "$@" -o "$out" "$ROOT/src/$src"; "${CROSS}strip" "$out"; chmod 755 "$out"
}
cc usr/bin/camweb        camweb.c        -O2 -static
cc usr/bin/button_daemon button_daemon.c -Os -static
cc usr/bin/snapcmd       snapcmd.c       -O2 -static
cc usr/local/buttond     buttond.c       -O2 -static -no-pie
cc usr/local/mdnsd       mdnsd.c         -O2 -static -no-pie
cc usr/local/onvifd      onvifd.c        -O2 -static -no-pie -lpthread
cc usr/local/mqttpub     mqttpub.c       -Os -static -no-pie
cc usr/local/sendsock    sendsock.c      -O2 -static
cc usr/local/snap_send   snap_send.c     -Os -static -no-pie
cc usr/local/mtd_update  mtd_update.c    -O2 -static -no-pie
cc uapply                uapply.c        -Os -static -no-pie
for h in "$ROOT"/build/addresses/*.h; do
	v=$(basename "$h" .h); mkdir -p "$K/inc"; cp "$h" "$K/inc/anyka_addr.h"
	cc "hook/$v.so" snap_hook.c -I"$K/inc" -shared -fPIC -O2 -DTALK_AUDIO -lpthread
	# musl renames time(), stat() and others to *_time64. uClibc has no such symbols and the first
	# call would silently kill a thread of the camera application.
	"${CROSS}readelf" -W --dyn-syms "$K/hook/$v.so" | grep -E 'UND +[^ ]*time64' && die "snap_hook.c uses a function that does not exist on the camera"
done
rm -rf "$K/inc"

# wget with HTTPS for the one-click update in the WebUI: BusyBox, unmodified, only this applet.
# The camera's own BusyBox 1.30 is too old for GitHub's TLS. KCONFIG_NOTIMESTAMP keeps it byte-identical.
BB=busybox-1.36.1; BB_SHA=b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
BUSYBOX=${BUSYBOX:-$ROOT/build/cache/$BB.tar.bz2}
if [ ! -f "$BUSYBOX" ]; then
	mkdir -p "$(dirname "$BUSYBOX")"
	curl -fsSL -o "$BUSYBOX" "https://busybox.net/downloads/$BB.tar.bz2" || die "cannot download $BB.tar.bz2, put it at $BUSYBOX or set BUSYBOX"
fi
echo "$BB_SHA  $BUSYBOX" | sha256sum -c --quiet - || die "$BUSYBOX has the wrong checksum"
B=$(mktemp -d); tar -xjf "$BUSYBOX" -C "$B"
(
	export KCONFIG_NOTIMESTAMP=1   # for every step: the date otherwise lands in the version string
	cd "$B/$BB"; make allnoconfig >/dev/null
	for o in STATIC LFS LONG_OPTS WGET FEATURE_WGET_LONG_OPTIONS FEATURE_WGET_TIMEOUT FEATURE_WGET_HTTPS TLS; do
		sed -i "s/^# CONFIG_$o is not set/CONFIG_$o=y/" .config
	done
	sed -i "s|^CONFIG_CROSS_COMPILER_PREFIX=.*|CONFIG_CROSS_COMPILER_PREFIX=\"$CROSS\"|" .config
	{ yes "" || true; } | make oldconfig >/dev/null
	grep -q '^CONFIG_FEATURE_WGET_HTTPS=y' .config
	make -j"$(nproc)" busybox >/dev/null 2>&1
) || die "building wget from $BB failed"
install -m 755 "$B/$BB/busybox" "$K/usr/local/wget"; rm -rf "$B"

cp "$ROOT"/rootfs/local/* "$K/usr/local/"; chmod 755 "$K"/usr/local/*.sh
cp "$ROOT/rootfs/www/index.html" "$K/usr/local/www/"
cp "$ROOT"/rootfs/share/*.mp3 "$K/usr/share/"
cp -r "$ROOT/build/patches" "$K/patches"
cp "$ROOT/build/assemble.sh" "$ROOT/build/pack.sh" "$K/"
echo "$VER" > "$K/usr/local/fw_version"
# Time of the commit, so that the WebUI can tell whether a release is older or newer. In a source
# archive git has filled it in (.gitattributes), in a clone ask git. 0 = unknown.
CT=$(cat "$ROOT/build/COMMIT_TIME"); case $CT in ''|*[!0-9]*) CT=$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || echo 0);; esac
echo "$CT" > "$K/usr/local/fw_time"
for s in "$K"/usr/local/*.sh "$K/assemble.sh" "$K/pack.sh"; do sh -n "$s" || die "syntax error in $s"; done
