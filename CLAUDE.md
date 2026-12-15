# LSC camera project

- Dead camera, recovery or UART: read `sd/recovery/FOR_CLAUDE.md` first. Only `mtd7` may ever be written.
- Sources: `src/` (programs), `rootfs/` (scripts, WebUI), `build/patches/` (changes to vendor scripts). Build with `build/build.sh stock_mtd7.bin`; it needs a stock dump (vendor 6.2802.61.133 or 6.2802.78.158) and refuses other versions. `build/assemble.sh` must stay plain BusyBox sh without dates or randomness: PC and camera have to produce the same image.
- Firmware version = 7-character commit hash, no suffixes. Commit first, then build.
- The newest firmware is always the single `.bin` in `firmware/` (local only, see `firmware/LATEST.txt`). After flashing and checking a release, always run `python firmware/publish.py <image.bin> <hash>`: it updates `firmware/` and rebuilds the recovery kit.
- Firmware `b301368` and older: do not use the WebUI firmware update, it can be interrupted mid-write. `DO_RECOVER` does not work there either (`sd/recovery/TECHNICAL.md`, sections 3 and 7).
- This repository is meant to be public. Never commit WiFi passwords, the master password, camera logs, private addresses or names, firmware images, dumps or other vendor binaries.
