#!/bin/sh
# LCS-IndoorCam-Hack - config-driven cardless autorun. NO hardcoded values
# (except default password). Reads /etc/config/cam.conf (or SD /mnt/cam.conf for a
# new camera). Writes ONLY /tmp + /etc/config (jffs2), NEVER flash.

CFG=/etc/config/cam.conf
# New camera: mount SD early and pull config from it if not yet on device
if [ ! -f "$CFG" ]; then
  mount | grep -q ' /mnt ' || /usr/sbin/tf_mount.sh 2>/dev/null || mount -t vfat /dev/mmcblk0p1 /mnt 2>/dev/null
  [ -f /mnt/cam.conf ] && cp /mnt/cam.conf "$CFG" 2>/dev/null
fi
# defaults (overridden by config)
HOSTNAME=""; TIMEZONE=""; WIFI_SSID=""; WIFI_PASS=""; STATIC_IP=""; DNS_FALLBACK="1.1.1.1"
[ -f "$CFG" ] && . "$CFG"

# Master password default (only non-config hardcoded value)
[ -f /etc/config/master_pass ] || printf 'LSCActionCam' > /etc/config/master_pass

# Restart counter and reason. Every reboot path of ours writes its reason to .reboot_why
# first (WebUI, button, Home Assistant, firmware update, watchdogs below). No reason means
# the power was cut or the hardware watchdog reset the camera. Shown in the WebUI and MQTT.
BOOTS=`cat /etc/config/boot_count 2>/dev/null`
case "$BOOTS" in ''|*[!0-9]*) BOOTS=0;; esac
BOOTS=$((BOOTS + 1)); echo "$BOOTS" > /etc/config/boot_count
WHY=`head -c 160 /etc/config/.reboot_why 2>/dev/null`; rm -f /etc/config/.reboot_why
[ -n "$WHY" ] || WHY="power cut or watchdog"
echo "$WHY" > /tmp/last_reboot

# Health record: 10 min after boot and then once a day, one line about how the camera is
# doing. /etc/config/health.log keeps the last 30 (flash, one write a day), the SD card
# keeps up to 2000 in health.log. Counters are since this boot.
health_line() {
  U=`cut -d. -f1 /proc/uptime`
  MEM=`awk '/^MemAvailable:/{print $2}' /proc/meminfo`
  DBM=`awk '/wlan0:/{gsub(/\./,"",$4); print $4}' /proc/net/wireless 2>/dev/null`
  RR=`grep -c 'restart anyka' /tmp/rtsp_heal.log 2>/dev/null`
  AS=`grep -c 'tuya_ipc_notify_alarm hook installed' /tmp/snap_hook.log 2>/dev/null`
  RS=`grep -c 'soft restart' /tmp/rec_daemon.log 2>/dev/null`
  if grep -q ' /mnt ' /proc/mounts; then
    SD="`df -m /mnt 2>/dev/null | awk 'NR==2{print $4}'`MB free"
    grep ' /mnt ' /proc/mounts | grep -q ' ro[, ]' && SD="read-only"
  else SD="none"; fi
  echo "`date '+%Y-%m-%d %H:%M'` up=$((U / 86400))d$((U % 86400 / 3600))h boot=$BOOTS last_restart=\"$WHY\" rtsp_restarts=${RR:-0} anyka_starts=${AS:-0} rec_restarts=${RS:-0} mem_avail=${MEM:-?}kB wifi=${DBM:-?}dBm sd=$SD fw=`cat /usr/local/fw_version 2>/dev/null`"
}
(
  sleep 600
  while true; do
    L=`health_line`
    { tail -29 /etc/config/health.log 2>/dev/null; echo "$L"; } > /etc/config/health.new && mv /etc/config/health.new /etc/config/health.log
    if grep ' /mnt ' /proc/mounts | grep -q ' rw[, ]'; then
      echo "$L" >> /mnt/health.log
      [ "`wc -l < /mnt/health.log`" -gt 2000 ] && { tail -1500 /mnt/health.log > /mnt/health.new && mv /mnt/health.new /mnt/health.log; }
    fi
    sleep 86400
  done
) &

# Hostname: seed from cam.conf ONCE, then /etc/config/hostname (webui-editable) wins.
if [ ! -f /etc/config/.hostname_seeded ] && [ -n "$HOSTNAME" ]; then
  echo "$HOSTNAME" > /etc/config/hostname
  touch /etc/config/.hostname_seeded
fi
[ -s /etc/config/hostname ] && hostname "$(cat /etc/config/hostname)" 2>/dev/null

# Timezone from config
[ -n "$TIMEZONE" ] && echo "$TIMEZONE" > /etc/config/TZ
[ -f /etc/config/TZ ] && export TZ="$(cat /etc/config/TZ)"

# WiFi from config (self-heal if missing)
if [ -n "$WIFI_SSID" ] && [ ! -f /etc/config/wpa_supplicant.conf ]; then
cat > /etc/config/wpa_supplicant.conf << WPA
ctrl_interface=/var/run/wpa_supplicant
network={
    ssid="$WIFI_SSID"
    scan_ssid=1
    key_mgmt=WPA-PSK
    psk="$WIFI_PASS"
}
WPA
fi
sed -i '/^has_config_wifi/s/= 0/= 1/' /etc/config/_ht_sw_settings.ini 2>/dev/null
esc() { printf '%s' "$1" | sed 's/[\\/&]/\\&/g'; }   # for the right side of s///
[ -n "$WIFI_SSID" ] && sed -i "s/^wifi_ssid .*/wifi_ssid                      = $(esc "$WIFI_SSID")/" /etc/config/_ht_sw_settings.ini 2>/dev/null
[ -n "$WIFI_PASS" ] && sed -i "s/^wifi_pwd .*/wifi_pwd                       = $(esc "$WIFI_PASS")/" /etc/config/_ht_sw_settings.ini 2>/dev/null

# WiFi LOCK: keep wlan0 on the configured SSID only; never let the native scan
# logic drift onto an open/foreign AP (e.g. an open "free" network). If it ever
# drifts or drops, re-assert the cam.conf SSID via the native station helper.
if [ -n "$WIFI_SSID" ]; then
(
  sleep 30
  while true; do
    [ -f /tmp/wifi_changing ] && { sleep 5; continue; }   # wifi_change.sh is trying another network
    eval "$(grep -E '^WIFI_(SSID|PASS)=' "$CFG")"         # it may have been changed in the WebUI
    ST=`wpa_cli -iwlan0 status 2>/dev/null | sed -n 's/^wpa_state=//p'`
    CUR=`wpa_cli -iwlan0 status 2>/dev/null | sed -n 's/^ssid=//p'`
    if [ "$ST" = "COMPLETED" ] && [ "$CUR" = "$WIFI_SSID" ]; then
      sleep 30; continue
    fi
    if [ -n "$WIFI_PASS" ]; then /usr/sbin/station_connect.sh 3 "$WIFI_SSID" "$WIFI_PASS"
    else /usr/sbin/station_connect.sh 1 "$WIFI_SSID"; fi >/dev/null 2>&1
    sleep 20
  done
) &
fi

# Recording enabled by default on a fresh camera (webui can turn it off). rec_on default
[ -f /etc/config/rec_on ] || echo 1 > /etc/config/rec_on
# MOTION-REC-FIX: open native recorder channel + enable detection at boot.
# anyka resets record_switch=0 (and can reset md_switch); re-assert them BEFORE anyka
# reads its config, so native_sd_record works (CHN2 open) and frame-diff MD runs.
sed -i "s/^record_switch.*/record_switch                  = 1/; s/^md_switch.*/md_switch                      = 1/; s/^md_sensitivity.*/md_sensitivity                 = 2/" /etc/config/_ht_sw_settings.ini 2>/dev/null

# RTSP password: the hook (snap_hook.c) moves anyka's native rtsp_demo to loopback :8554 and
# serves :554 itself, asking for the master password. Nothing to do here except the health
# probe below, which must talk to :8554. (An old separate rtspd front on :1554 once made cam2
# reboot overnight: its health probe hit the password-protected port. Do not bring that back.)

# Status LED control script (respects on/off argument)
cat << 'LEDEOF' > /tmp/state_led.sh
#!/bin/sh
led=/sys/class/leds/state_led
echo none > ${led}/trigger 2>/dev/null
# The saved preference always wins: anyka_ipc calls "state_led.sh on" every time IT starts.
grep -q '^state_led_switch *= *0' /etc/config/_ht_sw_settings.ini 2>/dev/null && set -- off
if [ "$1" = "off" ]; then echo 0 > ${led}/brightness 2>/dev/null; else echo 1 > ${led}/brightness 2>/dev/null; fi
exit 0
LEDEOF
chmod +x /tmp/state_led.sh
mount --bind /tmp/state_led.sh /usr/sbin/state_led.sh 2>/dev/null
sh /usr/sbin/state_led.sh on 2>/dev/null

# One password for WebUI, telnet and FTP: /etc/config/master_pass. /etc/shadow is a link to
# /etc/config/shadow, which must match it. (A shadow file with the DEFAULT password used to be
# mounted over it here at every boot, so telnet and FTP forgot a changed password.)
# Written only when it does not match, so a normal boot writes nothing to flash.
sync_shadow() {
  S=/etc/config/shadow
  MP=$(head -n 1 /etc/config/master_pass)
  OLD=$(sed -n 's/^root:\([^:]*\):.*/\1/p' $S 2>/dev/null | head -n 1)
  SALT=$(printf '%s\n' "$OLD" | sed -n 's/^\$1\$\([^$]*\)\$.*/\1/p')
  if [ -n "$SALT" ] && [ "$(printf '%s' "$MP" | mkpasswd -m md5 -S "$SALT" -P 0)" = "$OLD" ]; then return; fi
  HASH=$(printf '%s' "$MP" | mkpasswd -m md5 -P 0)
  case "$HASH" in '$1$'*) ;; *) HASH='*' ;; esac   # hashing failed: lock the login, never open it
  { echo "root:$HASH:18943:0:99999:7:::"
    echo "bin:*:10933:0:99999:7:::"
    echo "daemon:*:10933:0:99999:7:::"
    echo "nobody:*:10933:0:99999:7:::"; } > $S.new && mv $S.new $S
}
sync_shadow
# telnet/FTP: started by services.sh only when switched on (TELNET_ENABLE / FTP_ENABLE)

# Speaker amplifier GPIO 69
echo 69 > /sys/class/gpio/export 2>/dev/null
echo out > /sys/class/gpio/gpio69/direction 2>/dev/null
echo 1 > /sys/class/gpio/gpio69/value 2>/dev/null

# WebUI: camweb serves /usr/local/www directly (/tmp/www first, for development). Older
# firmware copied it to /etc/config at every boot, which wore the flash and took a fifth of it.
[ -d /etc/config/www ] && rm -rf /etc/config/www

# Network: DHCP by default, static only if STATIC_IP set. DNS fallback if none.
(
  sleep 12
  if [ -n "$STATIC_IP" ]; then
    # Runs forever: the stock WiFi watchdog can start udhcpc on a router outage, which takes
    # the static address away (this loop used to give up after 10 min -> camera gone for good).
    GW=`echo "$STATIC_IP" | cut -d. -f1-3`.1
    while true; do
      CUR=`ifconfig wlan0 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2`
      if [ "$CUR" != "$STATIC_IP" ]; then
        killall udhcpc 2>/dev/null
        ifconfig wlan0 "$STATIC_IP" netmask 255.255.255.0 up 2>/dev/null
      fi
      route -n 2>/dev/null | grep -q '^0\.0\.0\.0 ' || route add default gw "$GW" 2>/dev/null
      sleep 5
    done
  else
    # DHCP mode: a client that renews the lease and tells the router this camera's name
    # (the vendor one says "IPCamera" and is often not running any more)
    sh /usr/local/dhcp.sh
    # ensure DNS fallback if DHCP gave none
    k=0
    while [ $k -lt 24 ]; do
      if [ ! -s /etc/resolv.conf ] || ! grep -q nameserver /etc/resolv.conf 2>/dev/null; then
        echo "nameserver $DNS_FALLBACK" > /etc/resolv.conf 2>/dev/null
      fi
      k=$((k+1)); sleep 5
    done
  fi
) &

# Network guard (last resort). The gateway must have answered once since boot, so a camera
# in setup mode or with a ping-less router is never touched. Gateway silent 3 min ->
# reassociate; 30 min -> one reboot, at most once per 6 h (stamp survives reboot).
(
  sleep 120; bad=0; GWL=""
  while true; do
    G=`route -n 2>/dev/null | awk '$1=="0.0.0.0"{print $2; exit}'`
    if [ -n "$G" ] && ping -c 1 -W 3 "$G" >/dev/null 2>&1; then
      GWL=$G; bad=0
    elif [ -n "$GWL" ]; then
      bad=$((bad + 1))
      if [ $((bad % 6)) -eq 0 ]; then
        wpa_cli -i wlan0 reassociate >/dev/null 2>&1
        [ -z "$G" ] && sh /usr/local/dhcp.sh
      fi
      if [ "$bad" -ge 60 ]; then
        NOW=`date +%s`; LAST=`cat /etc/config/.net_reboot_at 2>/dev/null`; [ -z "$LAST" ] && LAST=0
        if [ $((NOW - LAST)) -ge 21600 ]; then
          echo "$NOW" > /etc/config/.net_reboot_at; echo "no network for 30 min" > /etc/config/.reboot_why; sync; reboot
        fi
        bad=30
      fi
    fi
    sleep 30
  done
) &

# SD hotswap watcher: mount + resume recording on insert; stop recording + umount on removal.
(
  while true; do
    if [ -b /dev/mmcblk0p1 ] || [ -b /dev/mmcblk0 ]; then
      if ! mount | grep -q ' /mnt '; then
        /usr/sbin/tf_mount.sh 2>/dev/null
        mkdir -p /mnt/DCIM/record /mnt/DCIM/.record_tmp 2>/dev/null
        touch /tmp/sd_ready
        # SD (re)inserted -> resume native recording (unless user turned it off)
        if [ "`cat /etc/config/rec_on 2>/dev/null`" != "0" ] && [ -x /usr/local/snap_send ]; then
          /usr/local/snap_send "RECORD 1" 2>/dev/null
        fi
      fi
    else
      if [ -f /tmp/sd_ready ]; then
        # SD removed -> stop the native recorder FIRST so it can't jam writing to a
        # gone mount (native SD recorder wedges otherwise), then lazy-umount.
        [ -x /usr/local/snap_send ] && /usr/local/snap_send "RECORD 0" 2>/dev/null
        sync; umount -l /mnt 2>/dev/null; rm -f /tmp/sd_ready
      fi
    fi
    sleep 3
  done
) &

# Recording housekeeping: keep continuous recording rolling by deleting the oldest
# clips when the card fills up (circular retention). Only touches /mnt/DCIM/record.
(
  while true; do
    if mount | grep -q ' /mnt '; then
      FREE=`df -k /mnt 2>/dev/null | awk 'NR==2{print $4}'`
      while [ -n "$FREE" ] && [ "$FREE" -lt 204800 ]; do
        OLD=`ls -1tr /mnt/DCIM/record/*/*.mp4 2>/dev/null | head -1`
        [ -z "$OLD" ] && break
        rm -f "$OLD" "$OLD".* 2>/dev/null
        FREE=`df -k /mnt 2>/dev/null | awk 'NR==2{print $4}'`
      done
      # Clips cut off by a power loss or reboot stay in .record_tmp forever (never finalized,
      # never moved to record/): drop files > 1 day old. Never the newest clip and its sidecars:
      # one started before NTP set the clock (1970 mtime) would look ancient.
      NEW=`ls -1t /mnt/DCIM/.record_tmp/*.mp4 2>/dev/null | head -1`
      for f in `find /mnt/DCIM/.record_tmp -type f -mtime +1 2>/dev/null`; do
        case "$f" in "$NEW"*) [ -n "$NEW" ] && continue ;; esac
        rm -f "$f"
      done
    fi
    sleep 60
  done
) &

# NTP time sync. After a power loss the router often comes up later than the camera, and a
# single try at boot then left the clock wrong until the next reboot. Retry every 30 s until
# it works, then resync every 6 h. (ntpd -q gives up by itself after ~10 s; timeout is a safety net.)
( sleep 25
  while true; do
    ok=0
    for s in 0.pool.ntp.org pool.ntp.org time.google.com; do timeout 20 ntpd -nq -p "$s" >/dev/null 2>&1 && { ok=1; break; }; done
    if [ "$ok" = 1 ]; then hwclock -w 2>/dev/null; sleep 21600; else sleep 30; fi
  done ) &

# Motion detection + recording is handled by the hook (frame-diff + native_sd_record).
# (shell motionrec.sh retired - hook does it in-process)

# mDNS, ONVIF, MQTT, telnet on/off
sh /usr/local/services.sh &

# Factory button handler (short=chime, long=reboot; override via /etc/config/btn_*.sh)
pgrep -f /usr/local/buttond >/dev/null || ( /usr/local/buttond ) &
pgrep -f rec_daemon >/dev/null || ( /usr/local/rec_daemon.sh ) &

# RTSP self-heal: the minimal native rtsp_demo (a thread inside anyka_ipc) can fail two ways:
#   (a) CRASH  - stops listening on :554, or
#   (b) WEDGE  - keeps listening and accepts TCP (clients go ESTABLISHED), but the server
#                thread hangs and never answers, so go2rtc/VLC get no media / "i/o timeout".
# A plain "is :554 listening" check MISSES the wedge (confirmed on cam3: :554 listened while
# DESCRIBE was totally silent). So we HEALTH-PROBE with a real DESCRIBE and require a
# "RTSP/1.0 200" reply. DESCRIBE alone creates no session, so it leaves no CLOSE_WAIT. If it
# stays unhealthy for 2 probes (~45 s) while anyka_ipc is alive, restart anyka_ipc (the app watchdog
# respawns it and rtsp_demo rebinds within ~15s). Grace delay + consecutive-miss count +
# growing cooldown (60 s .. 15 min) keep it from ever looping.
# busybox `nc -w` limits CONNECT only: on a wedged server nc waits forever, so `timeout` is
# what bounds the probe (verified on a real wedge 2026-12-03: plain nc hung, this failed in 6s).
# Probe the SERVER engine directly. With the RTSP password front on (fw baked), anyka's native
# rtsp_demo moves to loopback :8554 and our auth front owns :554 (an unauthenticated DESCRIBE to
# :554 would get 401, not 200 - probing it would reboot-loop). So probe whichever port the engine
# is really on: :8554 if that is listening, else stock :554. Both answer DESCRIBE without auth.
rtsp_ok() {
  RP=554; netstat -tln 2>/dev/null | grep -q '127.0.0.1:8554 ' && RP=8554
  printf 'DESCRIBE rtsp://127.0.0.1:%s/main_ch RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n\r\n' "$RP" \
    | timeout 6 nc -w 5 127.0.0.1 "$RP" 2>/dev/null | grep -q 'RTSP/1.0 200'
} 2>/dev/null
# Last-resort reboot: at most once per 30 min and never in the first 10 min after boot (that
# also bounds it while the clock is wrong before NTP). $1 = reason, kept in the persistent log.
guarded_reboot() {
  NOW=`date +%s`; LAST=`cat /etc/config/.rtsp_reboot_at 2>/dev/null`; [ -z "$LAST" ] && LAST=0
  [ "`cut -d. -f1 /proc/uptime`" -ge 600 ] || return 1
  [ $((NOW - LAST)) -ge 1800 ] || [ "$NOW" -lt "$LAST" ] || return 1
  { echo "=== `date` $1 -> REBOOT ==="; dmesg | tail -15; } >> /etc/config/rtsp_crash.log 2>/dev/null
  echo "`date +%H:%M:%S` $1 -> REBOOT" >> /tmp/rtsp_heal.log
  echo "$NOW" > /etc/config/.rtsp_reboot_at 2>/dev/null; echo "stream watchdog: $1" | head -c 160 > /etc/config/.reboot_why; sync; reboot
}
# The still picture can hang while RTSP goes on (cam4 2026-12-22, right after a start): the thread that
# takes it waits in the vendor's encoder driver forever (D state). No /snapshot.jpg, no motion
# detection, and killing anyka_ipc does not free such a thread. An old picture alone is no proof, so
# both must hold at every check for 3 min: the file does not change AND the same thread is in D state.
# Compares the file's time only with itself, so setting the clock does no harm. $1 = pid of anyka_ipc
hung=0; STUCK=; SNAP_AT=
snap_check() {
  S=`stat -c %Y /tmp/snapshot.jpg 2>/dev/null`; K=
  D=`cat /proc/$1/task/*/stat 2>/dev/null | sed -n 's/^\([0-9]*\) (.*) D .*/\1/p'`; D=`echo $D`
  if [ "$S" = "$SNAP_AT" ] && [ -n "$STUCK" ]; then
    for t in $STUCK; do case " $D " in *" $t "*) K="$K $t";; esac; done
    hung=$((hung + 1))
  else K=$D; hung=0; fi
  SNAP_AT=$S; STUCK=$K; [ -n "$K" ] || hung=0
  [ "$hung" -eq 9 ] && echo "`date +%H:%M:%S` still picture stopped, thread$K stuck in the driver" >> /tmp/rtsp_heal.log
  [ "$hung" -ge 9 ] && guarded_reboot "still picture stopped, thread$K stuck in the driver"
}
(
  sleep 90
  miss=0; n=0; cool=60; good=0; gone=0
  while true; do
    P=`pidof anyka_ipc`
    if [ -z "$P" ]; then
      # anyka_ipc not running at all. Seen on cam2 2026-12-08: /etc/config was full, service.sh
      # could not copy _ht_process.ini, the app watchdog got an empty process list and never
      # started anyka. (Restarting the app watchdog is no way out: it holds /dev/watchdog.)
      # After ~3 min: repair the list (make room by dropping our own crash log if needed), reboot.
      gone=$((gone + 1))
      if [ "$gone" -ge 9 ]; then
        if ! cmp -s /usr/local/_ht_process.ini /etc/config/_ht_process.ini; then
          FREEK=`df -k /etc/config 2>/dev/null | awk 'NR==2{print $4}'`
          [ -n "$FREEK" ] && [ "$FREEK" -lt 24 ] && rm -f /etc/config/rtsp_crash.log
          cp -f /usr/local/_ht_process.ini /etc/config/_ht_process.ini 2>/dev/null; sync
        fi
        guarded_reboot "anyka_ipc not running for `expr $gone \* 20` s (process list ok: `cmp -s /usr/local/_ht_process.ini /etc/config/_ht_process.ini && echo yes || echo no`)"
      fi
    else
      gone=0
      snap_check "$P"
      RSS=`grep VmRSS /proc/$P/status 2>/dev/null | grep -o '[0-9]*'`
      FDS=`ls /proc/$P/fd 2>/dev/null | wc -l`
      L554=`netstat -tln 2>/dev/null | grep -c '0.0.0.0:554 \|:::554 \|:554 '`
      # healthy = engine answers DESCRIBE 200 AND something is listening on the public :554
      # (native rtsp, or our auth front). Restarting anyka respawns both, so one path covers both.
      if rtsp_ok && [ "$L554" -ge 1 ]; then HLT=1; else HLT=0; fi
      n=$((n + 1))
      # sample the trend every ~1 min to tmpfs (no flash wear), keep it bounded
      [ $((n % 3)) -eq 0 ] && echo "`date +%H:%M:%S` up=`cut -d. -f1 /proc/uptime` rss=${RSS} fds=${FDS} l554=${L554} ok=${HLT}" >> /tmp/rtsp_mon.log
      [ $((n % 120)) -eq 0 ] && { tail -200 /tmp/rtsp_mon.log > /tmp/rtsp_mon.1 2>/dev/null; mv /tmp/rtsp_mon.1 /tmp/rtsp_mon.log 2>/dev/null; }
      if [ "$HLT" = "1" ]; then
        miss=0; good=$((good + 1)); [ "$good" -ge 90 ] && cool=60
      else
        good=0
        miss=$((miss + 1))
        if [ "$miss" -ge 2 ]; then
          # crash OR wedge: save context to a PERSISTENT log (one write per event) so we can
          # see the mechanism (crash = not listening; wedge = listening but no DESCRIBE 200;
          # leak = rss/fds/close_wait trending up), then restart.
          ES=`netstat -tn 2>/dev/null | grep ':554 ' | grep -c ESTABLISHED`
          CW=`netstat -tn 2>/dev/null | grep ':554 ' | grep -c CLOSE_WAIT`
          if [ "$L554" = "1" ]; then KIND="WEDGE (listening, no DESCRIBE 200)"; else KIND="CRASH (:554 not listening)"; fi
          {
            echo "=== RTSP UNHEALTHY `date` up=`cut -d. -f1 /proc/uptime`s -> $KIND ==="
            echo "anyka pid=$P rss=${RSS}kB fds=${FDS} est=${ES} close_wait=${CW} memfree=`sed -n 's/^MemFree:[^0-9]*\([0-9]*\).*/\1/p' /proc/meminfo`kB"
            echo "-- trailing samples --"; tail -10 /tmp/rtsp_mon.log 2>/dev/null
          } >> /etc/config/rtsp_crash.log
          echo "`date +%H:%M:%S` RTSP unhealthy ($KIND) -> restart anyka_ipc (ctx saved)" >> /tmp/rtsp_heal.log
          tail -c 8192 /etc/config/rtsp_crash.log > /tmp/rc.1 2>/dev/null && cp /tmp/rc.1 /etc/config/rtsp_crash.log
          kill $P 2>/dev/null
          # The kill does not always free it: on cam3 (2026-12-08 04:12) the encoder thread stayed
          # stuck in the kernel venc driver (D state, wchan=down), anyka_ipc stayed a zombie with
          # the same pid, the app watchdog never respawned it and RTSP was dead for 5 h. Only a
          # reboot frees such a thread -> reboot, at most once per 30 min and not in the first
          # 10 min after boot (also bounds it if the clock is wrong before NTP).
          k=0; while [ "$k" -lt 8 ] && [ "`pidof anyka_ipc`" = "$P" ]; do sleep 5; k=$((k + 1)); done
          [ "`pidof anyka_ipc`" = "$P" ] && guarded_reboot "anyka_ipc pid $P did not exit after kill (`grep State /proc/$P/status`)"
          miss=0
          sleep $cool; [ "$cool" -lt 900 ] && cool=$((cool * 2))   # back off if it does not help
        fi
      fi
    fi
    sleep 20
  done
) &


# 8. NTP cas sync (na pozadi, raz po boote)
(
  sleep 25
  for s in 0.pool.ntp.org 1.pool.ntp.org pool.ntp.org; do
    ntpd -nq -p "$s" 2>/dev/null && break
  done
  hwclock -w 2>/dev/null
  echo "[$(date)] NTP sync done" >> /tmp/autorun.log
) &
