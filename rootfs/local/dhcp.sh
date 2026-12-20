#!/bin/sh
# (Re)start the DHCP client under this camera's name, so the router lists it by its name and
# not as "IPCamera" (the vendor default), keeping the current address if the router agrees.
# Nothing to do with a static address (STATIC_IP in cam.conf). Used at boot, by the network
# watchdogs, after a WiFi change and after a new name in the WebUI.
S=`sed -n "s/^STATIC_IP=//p" /etc/config/cam.conf 2>/dev/null | sed "s/['\"]//g" | tail -1`
[ -n "$S" ] && exit 0
N=`head -1 /etc/config/hostname 2>/dev/null`; [ -n "$N" ] || N=`hostname`
CUR=`ifconfig wlan0 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2`
killall udhcpc 2>/dev/null
if [ -n "$CUR" ]; then udhcpc -i wlan0 -b -r "$CUR" -x "hostname:$N" >/dev/null 2>&1
else udhcpc -i wlan0 -b -x "hostname:$N" >/dev/null 2>&1; fi
exit 0
