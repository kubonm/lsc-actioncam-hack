# Instructions for AI assistants: camera recovery

Read this before helping with a dead LSC camera or releasing new firmware. Details are in `TECHNICAL.md`.

## Hard rules

1. Write **only `mtd7`** (0x300000, 5242880 bytes). Never UBOOT, ENV, CONFIG, DTB, KERNEL or ROOTFS.
   One exception: in Method A the stock bootloader itself saves `ht_fw_version` to ENV. Tell the user before using it.
2. In U-Boot use `sf update`, then `sf read` and compare. Never `sf erase` + `sf write`. Never `saveenv`.
3. Never tell the user to power-cycle while a write may be running.
4. Do not send anything to the serial port after `run rc_go`.
5. Check which firmware is really the newest: `git log`, and what the working cameras run. Do not trust file dates.
   Before adding a U-Boot command to the script, check that it exists: there is no `echo`, `test`, `sleep` or `setexpr`.
6. Do not recommend `update.tar` or `DO_RECOVER` for a dead `mtd7`. They cannot work (`TECHNICAL.md`, section 3).
7. Never put WiFi passwords, the master password or network details into tracked files. `logs/` is not in git.

## Helping with a dead camera

1. Is the WebUI on port 81 reachable? Then it is not a case for this kit.
2. Compare `kit.json` with the newest release. If it is older, rebuild the kit first (below).
3. Ask for the SD card in the PC and its drive letter. Run `prepare_sd.py X:`, with `--sd-only` for Method A.
   Method A first: proven by the OpenLSC project on a 3215672.3, not yet repeated with our firmware (`TECHNICAL.md`, section 4). `--wifi` asks for the password, so let the user run that variant.
4. For Method B the **user runs `RECOVER.bat` personally**: they hold the wires and need the live output and sounds.
   Do not run it hidden in the background.
5. Afterwards read the newest file in `logs/`. Proof of success is `RC-VERIFIED`, or a `--check` result with APP `OK`.
   "It booted" alone is not proof.
6. Check WebUI (81) and RTSP (554, with the WebUI password: without it the answer is 401, that is not a fault). Try more than once, the camera needs about a minute after boot.

One program at a time can use the COM port, and one chat at a time should work with a camera.

## After every firmware release

The kit must contain the version the cameras run:

```
python firmware/publish.py <image.bin> <commit hash>
python sd/recovery/test_recover.py
```

The image must be the final `mtd7` file, exactly 5242880 bytes. Versions have at most 15 characters. Check that
`/usr/local/fw_version` inside the image matches.

## Status

| Item | State |
|---|---|
| Writing `mtd7` over UART with `sf update` and CRC read-back | done on cam1, 2026-12-12 |
| Autonomous script in `recover.py` (wires released after the beep) | offline tests only |
| Method A, SD only | proven by the OpenLSC project on a 3215672.3, never tried by us |
| `update.tar` / `DO_RECOVER` on a dead `mtd7` | does not work |

Update this table when something has been tested. Open work is listed in `TECHNICAL.md`, section 7.
