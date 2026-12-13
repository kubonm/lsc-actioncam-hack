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
[ -f "$SD/mtd7_final.bin" ] || SD="/mnt"
SCFG="$SD/custom/configs/hack.conf"
FAC="$SD/_ak39_factory.ini"
IMG="$SD/mtd7_final.bin"
MU="$SD/mtd_update"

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

[ -f "$IMG" ] || { log "ERROR: missing $IMG"; exit 1; }
[ -f "$MU" ]  || { log "ERROR: missing $MU"; exit 1; }

# --- WiFi from factory ini (single source of truth) ---
ini_get(){ awk -F= -v k="$1" '$1==k{v=substr($0,length($1)+2); sub(/\r$/,"",v); print v; exit}' "$FAC" 2>/dev/null; }
WSSID="$(ini_get ssid)"
WPASS="$(ini_get passphrase)"
log "wifi from factory ini: ssid='$WSSID' passlen=$(printf '%s' "$WPASS" | wc -c)"
[ -n "$WSSID" ] || log "WARN: ssid empty in _ak39_factory.ini (camera may not join wifi after flash)"

# --- build the installed cam.conf: wifi (from factory ini) + one-shot chime ---
{
cat <<CAMHEAD
# AUTO-GENERATED during onboarding. Edit WiFi ONLY in _ak39_factory.ini.
HOSTNAME=lscactioncam
TIMEZONE=CET-1CEST,M3.5.0,M10.5.0/3
WIFI_SSID="$WSSID"
WIFI_PASS="$WPASS"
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
# --- one-shot success signal: blink the status LED 5x on first boot ---
# autorun.sh sources this file; this backgrounds a waiter that blinks state_led
# 5x after provisioning, then marks itself done so it never repeats.
if [ ! -f /etc/config/.provisioned ]; then
  ( sleep 10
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
  log "FLASH FAILED (rc=$RC) -> NOT rebooting; camera unchanged, telnet available for debug"
  rm -f /tmp/.autoflash_ran
  exit "$RC"
fi
