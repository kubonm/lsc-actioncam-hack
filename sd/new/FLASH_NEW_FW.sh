#!/bin/sh
# Manual trigger (fallback). Normally the camera flashes itself automatically
# after onboarding (AUTO_FLASH=1 in custom/configs/hack.conf) with no telnet.
# This wrapper is only needed if AUTO_FLASH=0, or to re-run the flash by hand.
# It derives WiFi from _ak39_factory.ini, flashes mtd7 (safe per-block verify)
# and reboots on success (5 LED blinks == success).
SD=/tmp/sd
[ -f "$SD/custom/scripts/autoflash.sh" ] || SD=/mnt
exec /bin/sh "$SD/custom/scripts/autoflash.sh" force
