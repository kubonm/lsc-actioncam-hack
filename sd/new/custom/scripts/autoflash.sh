#!/bin/sh
# Automatic cardless-firmware install for a NEW camera (no telnet needed).
# Runs in the SD onboarding environment (called from entrypoint.sh after the
# camera is up). What it does:
#   1. Reads WiFi ONLY from _ak39_factory.ini (the single place to edit) and
#      writes it into the installed cam.conf, so the permanent firmware joins
#      the same network automatically.
#   2. Flashes mtd7 with the bundled per-block-verify flasher (safe: on a bad
#      verify it returns non-zero and does NOT reboot).
#   3. On VERIFY OK it arms a one-shot 5x status-LED blink and reboots into the
#      permanent firmware. Five LED blinks after reboot == success.
# Argument "force" ignores the AUTO_FLASH toggle and the once-per-boot guard
# (used by the manual FLASH_NEW_FW.sh wrapper).

SD="/tmp/sd"
[ -d "$SD/custom" ] || SD="/mnt"
SCFG="$SD/custom/configs/hack.conf"
FAC="$SD/_ak39_factory.ini"
IMG="$SD/mtd7.bin"
MU="$SD/mtd_update"; [ -f "$MU" ] || MU="$SD/kit/usr/local/mtd_update"

mkdir -p "$SD/logs" 2>/dev/null
LOG="$SD/logs/autoflash.$(date +%Y%m%d_%H%M%S).log"
exec >>"$LOG" 2>&1
log(){ echo "[$(date +%H:%M:%S)] $*"; }

FORCE=0
[ "$1" = "force" ] && FORCE=1

AUTO_FLASH=1
[ -f "$SCFG" ] && . "$SCFG"

if [ "$FORCE" != "1" ]; then
  [ "$AUTO_FLASH" = "1" ] || { log "AUTO_FLASH=0 -> skip auto flash (telnet + FLASH_NEW_FW.sh still available)"; exit 0; }
  [ -f /tmp/.autoflash_ran ] && { log "already attempted this boot -> skip"; exit 0; }
fi
touch /tmp/.autoflash_ran

# A card forgotten in the camera would install the same again after every restart.
if [ "$FORCE" != "1" ] && [ -f /usr/local/fw_version ]; then
  log "our firmware $(cat /usr/local/fw_version) is already running -> nothing to do, remove the card (updates: WebUI)"; exit 0
fi

# --- backup of the whole flash, once per camera: the only way back to the original firmware ---
MAC=$(sed 's/://g' /sys/class/net/wlan0/address 2>/dev/null); BK="$SD/backup/${MAC:-camera}"
if [ ! -f "$BK/done" ]; then
  mkdir -p "$BK"; rm -f "$BK"/mtd*.bin
  log "saving a backup of the flash to $BK"
  for n in 0 1 2 3 4 5 6 7; do
    cat /dev/mtd$n > "$BK/mtd$n.bin" && sync && { [ "$n" = 6 ] || cmp -s "$BK/mtd$n.bin" /dev/mtd$n; } ||
      { log "ERROR: backup of mtd$n failed (card full?) -> nothing written"; exit 1; }
  done
  cat /proc/mtd > "$BK/partitions.txt"; cat /usr/share/BUNDLE /usr/share/VERSION > "$BK/version.txt"
  touch "$BK/done"; sync
fi

[ -f "$IMG" ] || [ -d "$SD/kit" ] || { log "no firmware on the card -> backup only"; exit 1; }
[ -f "$MU" ]  || { log "ERROR: missing $MU"; exit 1; }
# For example the camera's own backup copied here by mistake: it would be "installed" again after every restart.
[ -f "$IMG" ] && cmp -s "$IMG" /dev/mtd7 && { log "$IMG is what the camera already runs -> nothing to do"; exit 0; }

# --- is it the right camera? The image replaces drivers and the sensor setup, on other hardware
# or with another kernel the camera would not start any more. ---
WANT_BUNDLE=HT_IPC280KS2_GNA_TUYA_AK3918AV130L
WANT_KERNEL=40265afbf4343e83cde5c83db542277d
check_model() {
  grep -q '^mtd7: 00500000 .*"APP"' /proc/mtd || { log "ERROR: different flash layout"; return 1; }
  B=$(cat /usr/share/BUNDLE 2>/dev/null); K=$(md5sum < /dev/mtd4 | cut -c1-32)
  [ "$B" = "$WANT_BUNDLE" ] || { log "ERROR: unsupported model '$B'"; return 1; }
  [ "$K" = "$WANT_KERNEL" ] || { log "ERROR: unknown kernel $K"; return 1; }
}
check_model || { log "NOT SUPPORTED -> nothing written, see README.md"; exit 1; }

# --- no ready-made image on the card: build it here from the backup of this camera ---
if [ ! -f "$IMG" ]; then
  IMG="$SD/mtd7_built.bin"
  cmp -s "$BK/mtd7.bin" /dev/mtd7 || { log "ERROR: $BK/mtd7.bin is not what is in the flash -> nothing written"; exit 1; }
  sh "$SD/custom/scripts/build_on_camera.sh" "$SD" "$BK/mtd7.bin" "$IMG" ||
    { log "BUILD FAILED -> nothing written"; exit 1; }
fi

# --- WiFi from factory ini (single source of truth) ---
ini_get(){ awk -F= -v k="$1" '$1==k{v=substr($0,length($1)+2); sub(/\r$/,"",v); print v; exit}' "$FAC" 2>/dev/null; }
WSSID="$(ini_get ssid)"
WPASS="$(ini_get passphrase)"
log "wifi from factory ini: ssid='$WSSID' passlen=$(printf '%s' "$WPASS" | wc -c)"
[ -n "$WSSID" ] || log "WARN: ssid empty in _ak39_factory.ini (camera may not join wifi after flash)"

# cam.conf is read by a shell: single quotes, so that $ ` " \ in a password stay as they are
sq(){ printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }

# --- build the installed cam.conf: wifi (from factory ini) + one-shot chime ---
{
cat <<CAMHEAD
# AUTO-GENERATED during onboarding. Edit WiFi ONLY in _ak39_factory.ini.
HOSTNAME=lscactioncam
TIMEZONE=CET-1CEST,M3.5.0,M10.5.0/3
WIFI_SSID=$(sq "$WSSID")
WIFI_PASS=$(sq "$WPASS")
STATIC_IP=
DNS_FALLBACK=1.1.1.1
MDNS_ENABLE=1
ONVIF_ENABLE=1
MQTT_BROKER=
MQTT_PORT=1883
MQTT_TOPIC=lsccam
MQTT_USER=
MQTT_PASS=
CAMHEAD
cat <<'CAMTAIL'
# --- one-shot success signal on first boot: three ding-dongs + status LED blinks 5x ---
# autorun.sh sources this file; this backgrounds a waiter that plays the sound once the camera
# application can (snap.sock), blinks state_led 5x, then marks itself done so it never repeats.
if [ ! -f /etc/config/.provisioned ]; then
  ( n=0; while [ ! -S /tmp/snap.sock ] && [ $n -lt 120 ]; do sleep 1; n=$((n+1)); done
    sleep 8
    # three ding-dongs = done. The chime goes through the talk/ADEC path: the vendor file player
    # says OK but plays nothing once the camera application runs.
    snapcmd DONE 2>/dev/null | grep -q OK ||
      for c in 1 2 3; do snapcmd PING >/dev/null 2>&1; sleep 6; done   # older firmware without DONE
    L=/sys/class/leds/state_led
    echo none > "$L/trigger" 2>/dev/null
    n=0; while [ $n -lt 5 ]; do
      echo 0 > "$L/brightness" 2>/dev/null; sleep 1
      echo 1 > "$L/brightness" 2>/dev/null; sleep 1
      n=$((n+1))
    done
    touch /etc/config/.provisioned ) &
fi
CAMTAIL
} > /etc/config/cam.conf
cp /etc/config/cam.conf "$SD/cam.conf" 2>/dev/null
log "cam.conf installed (wifi from factory ini + one-shot success LED blink)"

# --- safe flash (per-block verify) ---
cp "$MU" /tmp/mtd_update && chmod +x /tmp/mtd_update
log "flashing mtd7 (per-block verify, ~30s, do NOT power off)..."
/tmp/mtd_update "$IMG" /dev/mtd7
RC=$?
log "mtd_update rc=$RC"
if [ "$RC" = 0 ]; then
  log "VERIFY OK -> rebooting into permanent firmware (expect 5 LED blinks on boot)"
  sync; sleep 1; reboot
else
  log "FLASH FAILED (rc=$RC), see the mtd_update lines above. INCOMPLETE = do not power off, run FLASH_NEW_FW.sh again over telnet"
  rm -f /tmp/.autoflash_ran
  exit "$RC"
fi
