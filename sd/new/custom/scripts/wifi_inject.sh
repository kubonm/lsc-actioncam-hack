#!/bin/sh
# Write WiFi credentials from _ak39_factory.ini into the PERSISTENT native config
# (/etc/config/_ht_sw_settings.ini) so an already-flashed decloud camera that was
# NEVER Tuya-paired can join WiFi. The native anyka app connects using
# has_config_wifi / wifi_ssid / wifi_pwd from this ini (NOT wpa_supplicant.conf),
# and on a factory-fresh unit wifi_pwd stays NULL -> no join. This writes it once.
#
# Runs in the SD factory/AP environment (root), writes jffs2 /etc/config, does NOT
# flash and does NOT reboot. After it runs: remove the SD and power-cycle; the
# decloud firmware then reads the creds and connects. Pair with AUTO_FLASH=0.

SD="/tmp/sd"
[ -f "$SD/_ak39_factory.ini" ] || SD="/mnt"
FAC="$SD/_ak39_factory.ini"
SW="/etc/config/_ht_sw_settings.ini"

mkdir -p "$SD/logs" 2>/dev/null
LOG="$SD/logs/wifi_inject.$(date +%Y%m%d_%H%M%S).log"
exec >>"$LOG" 2>&1
log(){ echo "[$(date +%H:%M:%S)] $*"; }

ini_get(){ awk -F= -v k="$1" '$1==k{v=substr($0,length($1)+2); sub(/\r$/,"",v); print v; exit}' "$FAC" 2>/dev/null; }
WSSID="$(ini_get ssid)"
WPASS="$(ini_get passphrase)"
log "ssid='$WSSID' passlen=$(printf '%s' "$WPASS" | wc -c)"
[ -n "$WSSID" ] || { log "ERROR: ssid empty in $FAC -> abort"; exit 1; }

# Drop any bind-mount the hack placed over the sw-settings file, so we edit the
# REAL jffs2 file (persists across reboot), not a temporary SD overlay.
umount "$SW" 2>/dev/null

# Ensure the real persistent file exists (seed from baked default if service.sh
# hasn't created it yet).
[ -f "$SW" ] || cp /usr/local/_ht_sw_settings.ini "$SW" 2>/dev/null
[ -f "$SW" ] || { log "ERROR: $SW missing and no baked default -> abort"; exit 1; }

# Rewrite the three [network] keys. ENVIRON (not -v) so any character in the
# SSID/password is taken literally (no awk escape processing).
WSSID="$WSSID" WPASS="$WPASS" awk '
  /^has_config_wifi/ { print "has_config_wifi                = 1"; next }
  /^wifi_ssid/       { print "wifi_ssid                      = " ENVIRON["WSSID"]; next }
  /^wifi_pwd/        { print "wifi_pwd                       = " ENVIRON["WPASS"]; next }
  { print }
' "$SW" > /tmp/_sw_inj.ini && cp /tmp/_sw_inj.ini "$SW" && sync
rm -f /tmp/_sw_inj.ini

log "injected into $SW:"
grep -E '^(has_config_wifi|wifi_ssid|wifi_pwd)' "$SW"
log "done -> remove SD and power-cycle; camera should join WiFi on next boot"
