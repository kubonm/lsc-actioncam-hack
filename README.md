# LSC indoor camera: local firmware without the cloud

Replacement application firmware for the LSC 1080p indoor camera (Anyka AK3918AV130, board HT-IPC280, sold with the
Tuya / LSC Smart Connect app). The camera works only in your own network. The SD card is needed once, for the
installation.

> **Use at your own risk.** A failed write leaves the camera dead until you recover it over UART
> (`sd/recovery/`). Keep a full backup of your own flash before you start.

![WebUI with the picture and its settings](docs/webui-light.png)

<details><summary>Dark theme and phone</summary>

![Recordings in the dark theme](docs/webui-dark.png)

![WebUI on a phone](docs/webui-phone.png)

</details>

## What it does

- **WebUI** on port 81 for computer and phone, light and dark: live picture, settings, recordings, logs, firmware
  update over WiFi
- **RTSP** `rtsp://CAMERA_IP:554/main_ch`, 1080p H.264, 15 fps by day and 10 fps at night
- **Motion detection** with recording to the SD card, oldest clips are deleted when the card is full
- **Two-way audio** from the WebUI, automatic IR night mode
- **ONVIF** (discovery, stream and snapshot address), **MQTT** motion and status messages, **mDNS** `<hostname>.local`
- **Self-healing:** restarts the stream when the vendor encoder stops, restores WiFi, sets the clock over NTP
- The Tuya cloud hosts are blocked in `/etc/hosts`

## Supported cameras

Bundle `HT_IPC280KS2_GNA_TUYA_AK3918AV130L` with Linux 4.4.302 of 14 November 2025, vendor version 6.2802.61.133.
The SD card checks the bundle, the kernel and the flash layout and writes nothing to a different camera. The WebUI
refuses an image made for another model (images up to `f77d9d1` carry no label, it asks). **The recovery kit trusts
you:** never put this firmware on another model, it would not start any more.

## Download

Ready-made files are on the [Releases](https://github.com/kubonm/lsc-actioncam-hack/releases) page:

| File | For |
|---|---|
| `new-camera-sd-card_<version>.zip` | a camera with the original firmware: unpack to an SD card, fill in your WiFi, done |
| `mtd7_<version>.bin` | a camera that already runs this firmware: update in the WebUI |
| `recovery-kit_<version>.zip` | a dead camera: recovery over UART |
| `SHA256SUMS.txt` | checksums |

The firmware image contains software of the camera manufacturer. It is meant only for owners of this camera.

## Security: read this first

Use the camera only in a network you trust and never forward its ports to the internet.

- The default login is `root` / `LSCActionCam`. Change it in the WebUI.
- The same password protects two-way audio (8189), telnet (23) and FTP (21). The last two give full access to the
  camera. Telnet can be switched off under *Services*.
- Forgotten password: hold the button on the camera for 15 seconds. The login is then the default one again.
- The live picture needs **no password**: RTSP, `/mjpeg`, `/live.mjpg` and `/snapshot.jpg` are open to everyone in the
  network. So is ONVIF. Settings, recordings, talking and the shell need the password.
- Everything is unencrypted HTTP.

## Build it yourself

You do not need the ready-made files. The sources contain no vendor software, the image is built from a backup of
your own camera.

1. Get the original `mtd7`, exactly 5242880 bytes: prepare the card from `sd/new/` **without** `mtd7_final.bin` and
   start the camera. It saves its whole flash to `backup/` on the card and changes no firmware. You need `backup/mtd7.bin`;
   keep the rest safe, it is the way back to the original firmware.
2. On Linux with `squashfs-tools`, `patch` and an `arm-linux-musleabi` cross compiler:

   ```sh
   CROSS=/opt/arm-linux-musleabi-cross/bin/arm-linux-musleabi- build/build.sh backup/mtd7.bin
   ```

   The result is `out/mtd7_<commit>.bin` and the flashing tool `out/mtd_update`. The script accepts only vendor
   version 6.2802.61.133: `src/snap_hook.c` calls functions inside the vendor program `anyka_ipc` by absolute address,
   so it must be exactly the same build. Other versions need their own addresses.
3. Optional: `python firmware/package.py out/mtd7_<commit>.bin out/mtd_update <commit>` makes the same files as on the
   Releases page.

`backup/mtd6.bin` contains your WiFi password. Never publish it.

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
| `firmware/` | `package.py`: files for a release, `publish.py`: local archive of released images |

A firmware version is the short hash of the commit it was built from.

## Known limits

- The vendor encoder stops about every two days. The camera notices it within a minute and restarts itself.
- RTSP offers one stream only, there is no low-resolution one.
- The first installation with the current flashing tool has not been repeated on a factory-new camera yet.

## Credits

Based on [tasarren/lsc-tuya-toolkit](https://github.com/tasarren/lsc-tuya-toolkit) (the SD card kit comes
from there) and through it on [guino/LSCOutdoor1080P](https://github.com/guino/LSCOutdoor1080P).
Recovery notes also use [berobloom/LSC-1080p-Anyka-Decloud](https://github.com/berobloom/LSC-1080p-Anyka-Decloud).

Not affiliated with LSC, Action, Tuya or Anyka.

## License

Everything we wrote is in the public domain ([Unlicense](LICENSE)): do whatever you want with it.

We can only give away what is ours. Not covered are the scripts in `sd/new/` that come from tasarren/lsc-tuya-toolkit,
which states no license, and the camera manufacturer's software: the images on the Releases page, the settings files in
`sd/new/custom/configs/` and the quoted lines in `build/patches/`.
