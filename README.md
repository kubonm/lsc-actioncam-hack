# LSC indoor camera: local firmware without the cloud

Replacement application firmware for the LSC 1080p indoor camera (Anyka AK3918AV130, board HT-IPC280, sold with the
Tuya / LSC Smart Connect app). The camera works only in your own network. The SD card is needed once, for the
installation.

> **Use at your own risk.** A failed write leaves the camera dead until you recover it over UART
> (`sd/recovery/`). Keep a full backup of your own flash before you start.

## What it does

- **WebUI** on port 81: live picture, settings, recordings, logs, firmware update over WiFi
- **RTSP** `rtsp://CAMERA_IP:554/main_ch`, 1080p H.264, 15 fps by day and 10 fps at night
- **Motion detection** with recording to the SD card, oldest clips are deleted when the card is full
- **Two-way audio** from the WebUI, automatic IR night mode
- **ONVIF** (discovery, stream and snapshot address), **MQTT** motion and status messages, **mDNS** `<hostname>.local`
- **Self-healing:** restarts the stream when the vendor encoder stops, restores WiFi, sets the clock over NTP
- The Tuya cloud hosts are blocked in `/etc/hosts`

## Supported firmware

Only vendor version **6.2802.61.133** (`/usr/share/VERSION`, bundle `HT_IPC280KS2_GNA_TUYA_AK3918AV130L`).
`src/snap_hook.c` calls functions inside the vendor program `anyka_ipc` by absolute address, so it must be exactly
the same build. `build/build.sh` checks this and refuses anything else. Other versions need their own addresses.

## Security: read this first

Use the camera only in a network you trust and never forward its ports to the internet.

- The default login is `root` / `LSCActionCam`. Change it in the WebUI.
- **Known problem:** the new password applies to the WebUI permanently, but telnet (23) and FTP (21) go back to the
  default password after every reboot. Both give full access to the camera.
- The live picture needs **no password**: RTSP, `/mjpeg`, `/live.mjpg` and `/snapshot.jpg` are open to everyone in the
  network. So are ONVIF and the two-way audio port (8189). Settings, recordings and the shell need the password.
- Everything is unencrypted HTTP.

## Build

This repository contains no vendor software. You build the image from a backup of your own camera.

1. Get a stock `mtd7` dump, exactly 5242880 bytes: prepare the card from `sd/new/` **without** a firmware image, start
   the camera, then over telnet: `cat /dev/mtd7 > /tmp/sd/stock_mtd7.bin; sync`.
   Save `/dev/mtd0` to `/dev/mtd6` the same way. They are your backup.
2. On Linux with `squashfs-tools`, `patch` and an `arm-linux-musleabi` cross compiler:

   ```sh
   CROSS=/opt/arm-linux-musleabi-cross/bin/arm-linux-musleabi- build/build.sh stock_mtd7.bin
   ```

   The result is `out/mtd7_<commit>.bin` and the flashing tool `out/mtd_update`.

Do not publish your dump or the built image: they contain the manufacturer's software.

## Install

- **New camera:** see [sd/new/README.md](sd/new/README.md).
- **Camera that already runs this firmware:** WebUI, *System*, *Firmware update*. The camera stops everything else,
  writes only what differs, reads every byte back and restarts by itself. Do not cut the power meanwhile.
- **Dead camera:** see [sd/recovery/README.md](sd/recovery/README.md).

Only the application partition `mtd7` is ever written. Bootloader, kernel and root filesystem stay original.

## Repository

| Path | Content |
|---|---|
| `src/` | our programs: `camweb` (web server), `snap_hook` (loaded into `anyka_ipc`), `mtd_update` (flashing), `mqttpub`, `onvifd`, `mdnsd`, button and helper tools |
| `rootfs/` | scripts, WebUI and sounds that are added to the image |
| `build/` | build script and small patches for the vendor scripts |
| `sd/new/` | SD card for the first installation |
| `sd/recovery/` | recovery of a dead camera over UART |
| `firmware/` | `publish.py`: local archive of released images |
| `ptzlib/`, `docker/` | `ptzctl` for models with a motor, from the upstream project |

A firmware version is the short hash of the commit it was built from.

## Known limits

- The vendor encoder stops about every two days. The camera notices it within a minute and restarts itself.
- RTSP offers one stream only, there is no low-resolution one.
- The first installation with the current flashing tool has not been repeated on a factory-new camera yet.

## Credits

Based on [tasarren/lsc-tuya-toolkit](https://github.com/tasarren/lsc-tuya-toolkit) (the SD card kit, `ptzlib/` and
`docker/` come from there) and through it on [guino/LSCOutdoor1080P](https://github.com/guino/LSCOutdoor1080P).
Recovery notes also use [berobloom/LSC-1080p-Anyka-Decloud](https://github.com/berobloom/LSC-1080p-Anyka-Decloud).

Not affiliated with LSC, Action, Tuya or Anyka. No license has been chosen yet.
