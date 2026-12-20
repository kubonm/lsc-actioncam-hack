#!/bin/sh
# (Re)start the optional services according to /etc/config/cam.conf.
# Called by autorun.sh at boot and by the WebUI after a change, so no reboot is needed.
# one at a time, or two quick changes start everything twice (a lock older than 15 s is a leftover)
n=0; while ! mkdir /tmp/.services.lock 2>/dev/null && [ $n -lt 15 ]; do sleep 1; n=$((n + 1)); done
trap 'rmdir /tmp/.services.lock 2>/dev/null' EXIT

MDNS_ENABLE=1; ONVIF_ENABLE=0; TELNET_ENABLE=0; FTP_ENABLE=0; MQTT_BROKER=; MQTT_PORT=1883; MQTT_TOPIC=lsccam; MQTT_USER=; MQTT_PASS=; MQTT_HA=1
# only these lines: cam.conf may also contain the one-shot LED blink of a new camera
eval "$(grep -E '^(MDNS_ENABLE|ONVIF_ENABLE|TELNET_ENABLE|FTP_ENABLE|MQTT_(BROKER|PORT|TOPIC|USER|PASS|HA))=' /etc/config/cam.conf 2>/dev/null)"
export MQTT_BROKER MQTT_PORT MQTT_TOPIC MQTT_USER MQTT_PASS MQTT_HA
killall mdnsd onvifd mqttpub 2>/dev/null
sleep 1
start() { "$@" </dev/null >/dev/null 2>&1 & }
[ "$MDNS_ENABLE" != 0 ] && start /usr/local/mdnsd wlan0
[ "$ONVIF_ENABLE" = 1 ] && start /usr/local/onvifd wlan0
[ -n "$MQTT_BROKER" ] && start /usr/local/mqttpub
# telnet and FTP give full root access and send the password unencrypted: off unless switched on
if [ "$TELNET_ENABLE" = 1 ]; then pidof telnetd >/dev/null || start /usr/sbin/telnetd -p 23
else killall telnetd 2>/dev/null; fi
if [ "$FTP_ENABLE" = 1 ]; then pgrep -f 'tcpsvd 0 21' >/dev/null || start tcpsvd 0 21 ftpd -w / -t 1800
else pkill -f 'tcpsvd 0 21' 2>/dev/null; fi
exit 0
