#!/bin/sh
# Join another WiFi and keep it only if it works: wifi_change.sh <file>
# <file>: line 1 = SSID, line 2 = password (empty = open network). Deleted at once.
# Until the camera has joined the new network and has an address, nothing is stored. Otherwise it
# returns to the old network, so a typo does not lock the owner out. Result: /tmp/wifi_result
SSID=$(sed -n 1p "$1"); PASS=$(sed -n 2p "$1"); rm -f "$1"
CONF=/etc/config/wpa_supplicant.conf; CFG=/etc/config/cam.conf
[ -n "$SSID" ] || exit 1
touch /tmp/wifi_changing                    # the WiFi lock in autorun.sh waits meanwhile
echo trying > /tmp/wifi_result
STATIC_IP=; eval "$(grep '^STATIC_IP=' $CFG 2>/dev/null)"

if [ -n "$PASS" ]; then /usr/sbin/station_connect.sh 3 "$SSID" "$PASS"; else /usr/sbin/station_connect.sh 1 "$SSID"; fi >/dev/null 2>&1
ok=0; n=0
while [ $n -lt 40 ]; do
  sleep 1; n=$((n + 1))
  S=$(wpa_cli -i wlan0 status 2>/dev/null)
  echo "$S" | grep -q '^wpa_state=COMPLETED' && echo "$S" | grep -qxF "ssid=$SSID" && { ok=1; break; }
done
if [ $ok = 1 ] && [ -z "$STATIC_IP" ]; then
  killall udhcpc 2>/dev/null; ifconfig wlan0 0.0.0.0
  udhcpc -i wlan0 -n -q -t 8 >/dev/null 2>&1 || ok=0      # -n: give up if there is no address
  [ $ok = 1 ] && udhcpc -i wlan0 -b >/dev/null 2>&1        # keep one running for renewals
fi

if [ $ok = 1 ]; then
  { echo "ctrl_interface=/var/run/wpa_supplicant"
    echo "network={"
    echo "    ssid=\"$SSID\""
    echo "    scan_ssid=1"
    if [ -n "$PASS" ]; then echo "    key_mgmt=WPA-PSK"; echo "    psk=\"$PASS\""; else echo "    key_mgmt=NONE"; fi
    echo "}"; } > $CONF.new && mv $CONF.new $CONF
  # WIFI_* in cam.conf is what autorun.sh enforces
  { grep -vE '^WIFI_(SSID|PASS)=' $CFG; echo "WIFI_SSID='$SSID'"; echo "WIFI_PASS='$PASS'"; } > $CFG.new && mv $CFG.new $CFG
  sync; echo ok > /tmp/wifi_result
else
  wpa_cli -i wlan0 reconfigure >/dev/null 2>&1             # the old network is still in $CONF
  if [ -z "$STATIC_IP" ]; then killall udhcpc 2>/dev/null; udhcpc -i wlan0 -b >/dev/null 2>&1; fi
  echo failed > /tmp/wifi_result
fi
rm -f /tmp/wifi_changing
