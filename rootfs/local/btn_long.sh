#!/bin/sh
echo 'button held 3 s' > /etc/config/.reboot_why; snapcmd PING; sync; sleep 1; reboot
