#!/bin/sh
# Motion-record controller v6 = v5, but it waits while no writable SD card is mounted on /mnt.
# Seen on cam1 (no card, rec_on=1): every motion burst sent RECORD 1, found no clip and ran
# three useless soft restarts. Now nothing is sent until a card is mounted read-write.
#
# Motion-record controller v5 = v4, but the health check no longer misreads normal recording.
# Measured on cam2 2026-12-04: the native recorder creates its clip in .record_tmp at once
# (28 B header) and then writes it in ~0.5 MB chunks, about every 22-24 s in daylight and
# less often at low bitrate. v4 called 20 s without growth a stall, so it "soft restarted"
# healthy recordings and cut them into pieces. v5: the recorder is alive if it created this
# burst's clip; growth is only judged over NOGROW_JAM (150 s).
#
# Motion-record controller v4 = v3 health watchdog, but SOFT recovery (NO reboot).
# PART7 bug: the native SD recorder can stall after prolonged use - RECORD is sent and the
# hook logs "REC start", but the clip stops growing. v3 "recovered" by REBOOTING the whole
# camera - which is exactly why the camera restarted on motion (confirmed via the reboot
# stamp). v4 instead SOFT-RESTARTS the recording (RECORD 0 -> RECORD 1) to kick the native
# recorder while keeping the camera UP; after a few failed restarts it just stops that burst.
# It NEVER reboots. Normal recording (clip keeps growing) is untouched.
MOTION=${MOTION:-/tmp/motion_event}
SEND=${SEND:-/usr/local/sendsock}
REC_TMP=${REC_TMP:-/mnt/DCIM/.record_tmp}
REC_DIR=/mnt/DCIM/record
BURST=30
LOG=${LOG:-/tmp/rec_daemon.log}
GRACE=12                 # s after REC start: the recorder must have created this burst's clip
NOGROW_JAM=150           # s of zero growth of that clip = jammed (normal gap is ~24 s)

rec=0; until=0; recstart=0; last_bytes=0; last_grow=0; jam_tries=0; nocard=0

# Size of the clip this recording session created, or -1 if there is none yet.
# Clip names carry their start time: <date>_<time>_<epoch>_01.mp4. The recorder starts a
# clip a few seconds BEFORE the command (pre-roll), so allow 15 s of slack. Old orphaned
# clips in .record_tmp are much older and never match.
rec_bytes() {
    for f in $(ls -1t "$REC_TMP"/*.mp4 2>/dev/null); do
        e=$(basename "$f" | cut -d_ -f3)
        case "$e" in ''|*[!0-9]*) continue ;; esac
        if [ "$e" -ge $((recstart - 15)) ]; then stat -c %s "$f" 2>/dev/null || echo 0; return; fi
        break
    done
    echo -1
}

echo "$(date +%H:%M:%S) rec_daemon v6 started (pid $$)" >> "$LOG"
while :; do
    if [ "$(cat /etc/config/rec_on 2>/dev/null)" != "1" ]; then
        if [ "$rec" = "1" ]; then "$SEND" "RECORD 0" >/dev/null 2>&1; rec=0; fi
        sleep 2; continue
    fi
    # Only a real, writable card counts: the rootfs fstab can leave a tmpfs on /mnt, and vfat
    # is mounted errors=remount-ro, so a card error turns it read-only and nothing gets saved.
    card=$(grep '^/dev/mmcblk[^ ]* /mnt ' /proc/mounts | head -n 1 | cut -d' ' -f4)
    case "$card" in
        rw|rw,*) cardstate=ok ;;
        '') cardstate="no SD card mounted" ;;
        *) cardstate="SD card is read-only (card error)" ;;
    esac
    if [ "$cardstate" != ok ]; then
        if [ "$rec" = "1" ]; then "$SEND" "RECORD 0" >/dev/null 2>&1; rec=0; fi
        [ "$nocard" = "$cardstate" ] || echo "$(date +%H:%M:%S) $cardstate -> recording waits" >> "$LOG"
        nocard=$cardstate; sleep 5; continue
    fi
    if [ "$nocard" != "0" ]; then
        echo "$(date +%H:%M:%S) writable SD card mounted -> recording armed" >> "$LOG"; nocard=0
    fi
    now=$(date +%s)

    if [ -f "$MOTION" ]; then
        m=$(stat -c %Y "$MOTION" 2>/dev/null); case "$m" in ''|*[!0-9]*) m=0 ;; esac
        if [ "$m" -gt 0 ] && [ $((now - m)) -le 3 ]; then
            if [ "$rec" = "0" ]; then
                "$SEND" "RECORD 1" >/dev/null 2>&1; rec=1; recstart=$now
                last_bytes=-1; last_grow=$now
                echo "$(date +%H:%M:%S) motion -> REC start" >> "$LOG"
            fi
            until=$((now + BURST))
        fi
    fi

    # HEALTH WATCHDOG: only while armed and past the start grace period.
    # Stalled = no clip created for this session, or the clip did not grow for NOGROW_JAM.
    # On a stall, SOFT-RESTART the recording instead of rebooting.
    if [ "$rec" = "1" ] && [ $((now - recstart)) -ge "$GRACE" ]; then
        b=$(rec_bytes); why=""
        if [ "$b" -lt 0 ]; then
            why="no clip created ${GRACE}s after start"
        elif [ "$b" -gt "$last_bytes" ]; then
            last_bytes=$b; last_grow=$now; jam_tries=0         # healthy: clip exists / grows
        elif [ $((now - last_grow)) -ge "$NOGROW_JAM" ]; then
            why="clip did not grow for ${NOGROW_JAM}s"
        fi
        if [ -n "$why" ]; then
            if [ "$jam_tries" -lt 3 ]; then
                jam_tries=$((jam_tries + 1))
                echo "$(date +%H:%M:%S) HEALTH: $why -> soft restart #$jam_tries (RECORD 0/1, NO reboot)" >> "$LOG"
                "$SEND" "RECORD 0" >/dev/null 2>&1; sleep 2; "$SEND" "RECORD 1" >/dev/null 2>&1
                recstart=$(date +%s); last_bytes=-1; last_grow=$recstart
            else
                echo "$(date +%H:%M:%S) HEALTH: $why, recorder not recovering -> stop this burst (NO reboot)" >> "$LOG"
                "$SEND" "RECORD 0" >/dev/null 2>&1; rec=0; jam_tries=0
            fi
        fi
    fi

    if [ "$rec" = "1" ] && [ "$now" -ge "$until" ]; then
        "$SEND" "RECORD 0" >/dev/null 2>&1; rec=0
        echo "$(date +%H:%M:%S) burst end -> REC stop" >> "$LOG"
    fi
    sleep 1
done
