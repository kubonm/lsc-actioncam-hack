# LSC indoor camera: local firmware without the cloud

Replacement application firmware for the LSC 1080p indoor camera (Anyka AK3918AV130, board HT-IPC280, sold with the
Tuya / LSC Smart Connect app). The camera works only in your own network. The SD card is needed once, for the
installation.

> **Use at your own risk.** A failed write leaves the camera dead until you recover it
> (`sd/recovery/`). Keep a full backup of your own flash before you start.

![WebUI with the picture and its settings](docs/webui-light.png)

## What it does

- **WebUI** on port 81 for computer and phone, light and dark: live picture, settings, recordings, logs, firmware.
  Settings can be saved to a file that another camera can load (without name, WiFi, address and passwords)
- **Update over WiFi** with one click: the WebUI tells when a newer release is out (your browser asks GitHub, at most
  every 6 hours). The camera downloads the image and writes it only if its SHA-256 matches the one GitHub gave the
  browser. A camera with a newer firmware than the release is left alone
- **RTSP** `rtsp://NAME:PASSWORD@CAMERA_IP:554/main_ch`, 1080p H.264, 15 fps, 10 fps when it is dark. The user
  name is the camera name (or `root`), the password is the WebUI password. Use RTSP over TCP (VLC, ffmpeg, go2rtc
  and Home Assistant do).
- **Picture quality:** in Auto (default) the camera measures whether viewers get the picture late and adjusts the
  detail to what its WiFi can carry. Smooth, Balanced and Detailed are fixed. Changes do not interrupt the stream
- **Motion detection** with recording to the SD card, oldest clips are deleted when the card is full
- **Two-way audio** from the WebUI and over RTSP as a standard ONVIF backchannel (G.711 u-law), which go2rtc finds by
  itself. One person can talk at a time, the others keep the picture
- Automatic IR night mode
- **ONVIF** (discovery, stream and snapshot address), **mDNS** `<hostname>.local`
- **Home Assistant** over MQTT: the camera adds itself with motion, recording, night vision, status light, chime,
  restart, WiFi signal, free space on the SD card and why it last restarted
- **Self-healing:** restarts the stream when the vendor encoder stops, restores WiFi, sets the clock over NTP
- **Health record:** the WebUI shows why the camera last restarted (WebUI, button, Home Assistant, update,
  watchdog, or a power cut). Once a day it writes one line about uptime, restarts, memory, WiFi and the SD card to
  `/etc/config/health.log` (last 30) and `health.log` on the SD card
- The Tuya cloud hosts are blocked in `/etc/hosts`

## Supported cameras

LSC Smart Connect indoor camera 1080p from Action, article **3215672.2** or **3215672.3** (on the box). The plain
`3215672` without a suffix is a different camera.

Inside: bundle `HT_IPC280KS2_GNA_TUYA_AK3918AV130L`, Linux 4.4.302 of 14 November 2025, vendor version 6.2802.61.133
or 6.2802.78.158.
The SD card checks the bundle, the kernel and the flash layout and writes nothing to a different camera. The WebUI
refuses an image made for another model (images up to `f77d9d1` carry no label, it asks). **The recovery kit trusts
you:** never put this firmware on another model, it would not start any more.

## Download

Ready-made files are on the [Releases](https://github.com/kubonm/lsc-actioncam-hack/releases) page:

| File | For |
|---|---|
| `new-camera-sd-card_<version>.zip` | a camera with the original firmware: unpack to an SD card, fill in your WiFi, done. Contains no vendor software, the camera builds the firmware from its own |
| `mtd7_<version>.bin` | a camera that already runs this firmware: update in the WebUI |
| `dead-camera-sd-card_<version>.zip` | a dead camera: copy to an SD card, no opening, no wires |
| `recovery-kit_<version>.zip` | a dead camera that the card did not help: recovery over UART |
| `SHA256SUMS.txt` | checksums |

The images contain software of the camera manufacturer. It is meant only for owners of this camera.

## Security: read this first

Use the camera only in a network you trust and never forward its ports to the internet.

- The default login is `root` / `LSCActionCam`. Change it in the WebUI.
- The same password protects RTSP (554), two-way audio (8189), telnet (23) and FTP (21). The last two give full access to the
  camera, so both are off by default: switch them on under *Services* when you need them. Holding the button for
  7 seconds turns telnet on until the next restart.
- Forgotten password: hold the button on the camera for 15 seconds. The login is then the default one again.
- The live picture in the browser needs **no password**: `/mjpeg`, `/live.mjpg` and `/snapshot.jpg` are open to
  everyone in the network. So is ONVIF discovery. RTSP, settings, recordings, talking and the shell need the password.
  To open RTSP again without a password, write `0` into `/etc/config/rtsp_auth` and restart the camera.
  Talking over RTSP does not work then.
- Everything is unencrypted HTTP.

## Build it yourself

You do not need the ready-made files. The sources contain no vendor software, the image is built from a backup of
your own camera.

1. Get the original `mtd7`, exactly 5242880 bytes: prepare the card from `sd/new/` **without** `kit/` and
   `mtd7.bin` and start the camera. It saves its whole flash to `backup/<MAC>/` on the card and changes no firmware. You need the
   `mtd7.bin` from there; keep it all safe, it is the way back to the original firmware.
2. On Linux with `squashfs-tools`, a C compiler and an `arm-linux-musleabi` cross compiler:

   ```sh
   CROSS=/opt/arm-linux-musleabi-cross/bin/arm-linux-musleabi- build/build.sh mtd7.bin
   ```

   It downloads the BusyBox 1.36.1 source once into `build/cache/` (checked by SHA-256; or set `BUSYBOX` to the
   tarball) for the small `wget` of the one-click update.
   The result is `out/mtd7_<commit>.bin` and the flashing tool `out/mtd_update`. The script accepts the
   vendor versions 6.2802.61.133 and 6.2802.78.158. `src/snap_hook.c` calls functions inside the vendor program
   `anyka_ipc`; their addresses are looked up by name, but with another version somebody has to check that they still
   do the same.
3. Optional: `build/release.sh` and `python firmware/package.py` make the same files as on the Releases page.

`mtd6.bin` contains your WiFi password. Never publish it.

## Install

- **New camera:** see [sd/new/README.md](sd/new/README.md).
- **Camera that already runs this firmware:** WebUI, *System*, *Firmware*: *Update* takes the newest release from GitHub,
  *Update from file* an image from your computer. The camera stops everything else, writes only what differs, reads
  every byte back and restarts by itself. Do not cut the power meanwhile.
- **Dead camera:** see [sd/recovery/README.md](sd/recovery/README.md).

Only the application partition `mtd7` is ever written. Bootloader, kernel and root filesystem stay original.

## Repository

| Path | Content |
|---|---|
| `src/` | our programs: `camweb` (web server), `snap_hook` (loaded into `anyka_ipc`), `mtd_update` (flashing), `mqttpub`, `onvifd`, `mdnsd`, button and helper tools |
| `rootfs/` | scripts, WebUI and sounds that are added to the image |
| `build/` | `build.sh`; `kit.sh` compiles our part, `assemble.sh` puts it into an original firmware; small patches for the vendor scripts |
| `sd/new/` | SD card for the first installation |
| `sd/recovery/` | recovery of a dead camera, by SD card or over UART |
| `firmware/` | `package.py`: files for a release, `publish.py`: local archive of released images |

A firmware version is the short hash of the commit it was built from.

## Known limits

- With vendor version 6.2802.61.133 underneath the video encoder stopped now and then, after 10 to 52 hours. Two cameras
  on 6.2802.78.158, which the ready-made image uses, ran 95 hours without it. If it happens, the camera notices it
  within a minute and restarts the stream.
- Rarely, seen once so far, the still picture stops after a start: `/snapshot.jpg` answers 503 and motion detection does
  not work, while RTSP goes on. A driver of the manufacturer waits forever. The camera notices it and restarts itself,
  not before 10 minutes after a start and at most once in 30 minutes.
- RTSP offers one stream only, there is no low-resolution one.
- The first installation was last done on a factory-new camera with a ready image on the card. Building the firmware
  on the camera itself (what the released zip does) has not been repeated on a factory-new one yet.

## Credits

Based on [tasarren/lsc-tuya-toolkit](https://github.com/tasarren/lsc-tuya-toolkit) (the SD card kit comes
from there) and through it on [guino/LSCOutdoor1080P](https://github.com/guino/LSCOutdoor1080P).
Recovery notes also use [berobloom/LSC-1080p-Anyka-Decloud](https://github.com/berobloom/LSC-1080p-Anyka-Decloud)
and [openlsc/firmware](https://github.com/openlsc/firmware).

Not affiliated with LSC, Action, Tuya or Anyka.

## License

Everything we wrote is in the public domain ([Unlicense](LICENSE)): do whatever you want with it.

We can only give away what is ours. Not covered are the scripts in `sd/new/` that come from tasarren/lsc-tuya-toolkit,
which states no license, and the camera manufacturer's software: the images on the Releases page, the settings files in
`sd/new/custom/configs/` and the quoted lines in `build/patches/`.
