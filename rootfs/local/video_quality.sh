#!/bin/sh
# Picture quality of the main stream, VIDEO_QUALITY in /etc/config/cam.conf (WebUI: Camera, Picture).
#   smooth    small keyframes: weak WiFi, dark noisy rooms
#   balanced  more detail (default, also for anything unknown)
#   detail    most detail, only close to the router
# service.sh runs it at boot, right after copying the encoder file and before the camera app starts.
# "video_quality.sh restart" (WebUI) also restarts the camera app if something changed.
SRC=/usr/local/_ht_hw_settings.ini; DST=/etc/config/_ht_hw_settings.ini; TMP=/tmp/hw_settings.new
case "`sed -n 's/^VIDEO_QUALITY=//p' /etc/config/cam.conf 2>/dev/null | tail -n 1`" in
  *smooth*) QP=36; GOP=30;;
  *detail*) QP=28; GOP=60;;
  *)        QP=32; GOP=60;;
esac
awk -v qp=$QP -v gop=$GOP '
  /^\[/ { main = ($0 ~ /^\[main_video_0\]/) }
  main && /^minqp/  { print "minqp       = " qp; next }
  main && /^goplen/ { print "goplen = " gop; next }
  { print }' "$SRC" > "$TMP" 2>/dev/null
# never hand the camera app a cut-off file (full /tmp): the copy from the firmware stays then
[ "`wc -l < "$TMP"`" -ge "`wc -l < "$SRC"`" ] && grep -q "^minqp       = $QP" "$TMP" || { rm -f "$TMP"; exit 1; }
cmp -s "$TMP" "$DST" && { rm -f "$TMP"; exit 0; }
cp "$TMP" "$DST" && cmp -s "$TMP" "$DST" || { cp "$SRC" "$DST"; rm -f "$TMP"; exit 1; }
rm -f "$TMP"
if [ "$1" = restart ]; then
  touch /tmp/.quality_restart        # the RTSP self-heal in autorun.sh waits one round longer
  kill `pidof anyka_ipc` 2>/dev/null   # /usr/bin/watchdog starts it again
fi
exit 0
