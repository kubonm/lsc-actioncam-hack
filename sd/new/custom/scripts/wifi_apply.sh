#!/bin/sh

SD_DIR="/tmp/sd"
CUSTOM_DIR="${SD_DIR}/custom"
CFG_FILE="${CUSTOM_DIR}/configs/wifi.conf"
DATETIME="$(date +%Y%m%d_%H%M%S)"
LOG_FILE="${SD_DIR}/logs/wifi.${DATETIME}.log"

log() {
    echo "[$(date +%Y-%m-%dT%H:%M:%S)] $*" >> "${LOG_FILE}"
}
exec >>"${LOG_FILE}" 2>&1

load_cfg() {
    # Defaults
    MODE=none
    SSID=""
    PASS=""
    SECURITY=0
    DHCP=1

    if [ -f "${CFG_FILE}" ]; then
        # shellcheck disable=SC1090
        . "${CFG_FILE}"
    fi

    # SINGLE SOURCE OF TRUTH: take WiFi creds from _ak39_factory.ini (the same
    # file autoflash uses), overriding wifi.conf, so WiFi is edited in ONE place.
    FAC="${SD_DIR}/_ak39_factory.ini"
    if [ -f "${FAC}" ]; then
        _s=$(awk -F= '$1=="ssid"{v=substr($0,length($1)+2);sub(/\r$/,"",v);print v;exit}' "${FAC}")
        _p=$(awk -F= '$1=="passphrase"{v=substr($0,length($1)+2);sub(/\r$/,"",v);print v;exit}' "${FAC}")
        if [ -n "${_s}" ] && [ "${_s}" != "YOUR_WIFI_SSID" ]; then
            SSID="${_s}"
            PASS="${_p}"
            MODE=sta
            [ "${SECURITY}" = "0" ] && SECURITY=3
        fi
    fi
}

stop_wifi_stack() {
    killall udhcpd >/dev/null 2>&1 || true
    killall udhcpc >/dev/null 2>&1 || true
    killall wpa_supplicant >/dev/null 2>&1 || true
    killall hostapd >/dev/null 2>&1 || true
}

start_sta() {
    if [ -z "${SSID}" ]; then
        log "STA: SSID is empty, skipping"
        return 1
    fi

    # Load the wifi driver in STATION mode. THIS is the step the old version was
    # missing: wifi_driver.sh sta does rmmod+insmod of atbm6x3x_wifi_usb and
    # "ifconfig wlan0 up", which is what actually CREATES wlan0. Without it wlan0
    # never appears (the factory had only loaded the radio in AP mode).
    if [ ! -x /usr/sbin/wifi_driver.sh ]; then
        log "STA: WARN /usr/sbin/wifi_driver.sh missing, aborting"
        return 1
    fi

    # CRITICAL: in the SD/factory environment the factory's own
    # "wifi_driver.sh ap" runs concurrently and insmods the SAME usb-wifi module.
    # Two simultaneous insmods corrupt the load ("insmod: Bad address") and no
    # wlan0 ever appears. So first wait for the factory wifi setup to finish, then
    # take sole ownership of the radio: stop (clean rmmod) -> settle -> load as
    # station. Retry a few times in case the USB dongle enumerates slowly.
    log "STA: waiting for factory 'wifi_driver.sh ap' to finish (avoid insmod race)..."
    s=0
    while [ ${s} -lt 35 ]; do
        pgrep -f 'wifi_driver.sh ap' >/dev/null 2>&1 || break
        sleep 1
        s=$((s+1))
    done
    log "STA: factory wifi settled after ${s}s; taking over radio"

    try=0
    while [ ${try} -lt 4 ]; do
        try=$((try+1))
        log "STA: driver load attempt ${try} (stop -> settle -> sta)"
        /usr/sbin/wifi_driver.sh stop >>"${LOG_FILE}" 2>&1 || true
        sleep 4
        /usr/sbin/wifi_driver.sh sta >>"${LOG_FILE}" 2>&1 || true
        w=0
        while [ ${w} -lt 12 ] && [ ! -e /sys/class/net/wlan0 ]; do
            sleep 1
            w=$((w+1))
        done
        if [ -e /sys/class/net/wlan0 ]; then
            log "STA: wlan0 present after attempt ${try} (${w}s)"
            break
        fi
        log "STA: wlan0 still absent after attempt ${try}, retrying"
        sleep 3
    done
    if [ ! -e /sys/class/net/wlan0 ]; then
        log "STA: wlan0 STILL absent after ${try} attempts -> genuine radio/driver fault"
        return 1
    fi
    ifconfig wlan0 up >/dev/null 2>&1 || true

    # Decisive diagnostic: dump every AP the radio can see, with frequency, so we
    # can tell whether the target SSID is even visible and on which band. The
    # camera's USB wifi (atbm6x3x) is 2.4GHz-only; a 5GHz-only SSID never appears.
    log "STA: scanning visible networks..."
    iwlist wlan0 scanning 2>/dev/null | awk '
        /Frequency:/ {match($0,/Frequency:[0-9.]+/); freq=substr($0,RSTART+10,RLENGTH-10)}
        /ESSID:/ {sub(/.*ESSID:/,""); print "  AP ssid="$0" freq="freq" GHz"}'
    log "STA: scan done; target ssid='${SSID}'"

    # Start wpa_supplicant and connect via the factory helper (handles WPA).
    mkdir -p /var/run/wpa_supplicant >/dev/null 2>&1 || true
    killall wpa_supplicant >/dev/null 2>&1 || true
    cat > /tmp/wpa_supplicant.conf <<'EOF'
ctrl_interface=/var/run/wpa_supplicant
update_config=1
EOF
    log "STA: starting wpa_supplicant"
    wpa_supplicant -B -iwlan0 -Dnl80211 -c /tmp/wpa_supplicant.conf >>"${LOG_FILE}" 2>&1 || true
    sleep 2

    log "STA: connecting ssid='${SSID}' security=${SECURITY}"
    /usr/sbin/station_connect.sh "${SECURITY}" "${SSID}" "${PASS}" >>"${LOG_FILE}" 2>&1 || true

    # Wait for association.
    c=0
    while [ ${c} -lt 25 ]; do
        ST=$(wpa_cli -iwlan0 status 2>/dev/null | grep -w wpa_state | cut -d= -f2)
        [ "${ST}" = "COMPLETED" ] && break
        sleep 1
        c=$((c+1))
    done
    log "STA: wpa_state=$(wpa_cli -iwlan0 status 2>/dev/null | grep -w wpa_state | cut -d= -f2) after ${c}s"

    if [ "${DHCP}" = "0" ]; then
        log "STA: DHCP disabled by config"
        return 0
    fi

    log "STA: starting udhcpc"
    killall udhcpc >/dev/null 2>&1 || true
    if [ -x /usr/share/udhcpc/default.script ]; then
        udhcpc -i wlan0 -n -t 12 -s /usr/share/udhcpc/default.script >>"${LOG_FILE}" 2>&1 || true
    else
        udhcpc -i wlan0 -n -t 12 >>"${LOG_FILE}" 2>&1 || true
    fi

    sleep 2
    IP=$(ifconfig wlan0 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2)
    log "STA: final wlan0 IP='${IP}'"
    log "STA: --- wpa_cli status ---"
    wpa_cli -iwlan0 status >>"${LOG_FILE}" 2>&1 || true
    return 0
}

load_cfg
log "wifi_apply starting (MODE=${MODE})"

case "${MODE}" in
    none|"")
        log "MODE=none, leaving wifi unchanged (set WIFI_MODE=sta in wifi.conf)"
        # Try to put wifi back into station mode after AP hijack.
        killall udhcpd >/dev/null 2>&1 || true
        ifconfig wlan0 0.0.0.0 >/dev/null 2>&1 || true
        # touch /tmp/wifi_is_8188 >/dev/null 2>&1 || true
        exit 0
        ;;
    sta)
        start_sta
        exit $?
        ;;
    *)
        log "Unknown MODE='${MODE}', doing nothing"
        exit 1
        ;;
esac
