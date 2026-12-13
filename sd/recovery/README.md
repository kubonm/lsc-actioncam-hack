# LSC camera recovery kit

Brings back an LSC indoor camera (Anyka AK3918AV130, HT-IPC280, 8 MB flash) whose application partition
`mtd7` is damaged. `recovery-kit_<version>.zip` from the Releases page already contains the firmware
(see `kit.json`). In a clone of the repository put your own image into the kit first:
`python prepare_sd.py --build ../../out/mtd7_<commit>.bin --version <commit>`.

Slovak quick guide: `NAVOD_SK.txt`. Background and lessons: `TECHNICAL.md`. For AI assistants: `FOR_CLAUDE.md`.

## Which method?

| Situation | Use |
|---|---|
| WebUI on port 81 still works | Normal WebUI update. Do not use this kit. |
| Camera is dead and still closed | **Method A**: SD card only. Experimental, costs 10 minutes. |
| Method A did not help, or the case is already open | **Method B**: UART. Proven way to write and verify. |
| U-Boot itself prints nothing on UART | External SPI programmer. This kit cannot help. |

`update.tar` and `DO_RECOVER` cards do **not** revive a camera with a dead `mtd7`. See `TECHNICAL.md`, section 3.

## Method A: SD card only (EXPERIMENTAL, not yet tried on a real camera)

No opening, no wires. The stock bootloader looks for `ht_recover_fw.conf` on the SD card at every power-on.

1. FAT32 card in the PC, then: `python prepare_sd.py D: --sd-only`
2. Insert the card into the camera while it is **off**.
3. Power on and wait **10 minutes**. Do not touch the power.
4. If the camera works: power off, **remove the card**, delete `ht_recover_fw.conf`, power on.
5. If not: go to Method B.

Know before you use it:
- Use it only on a camera that is already dead. The bootloader erases the whole partition first and does not
  compare the result with the image.
- On success the bootloader also saves the variable `ht_fw_version` to its environment (`mtd1`). It then skips
  that version. `prepare_sd.py` puts a unique version on each card, so for a second attempt prepare the card again.

## Method B: UART (touch the pads for about 15 seconds)

If this folder is on a network drive, copy it to a local disk first.

You need a USB-UART adapter set to **3.3 V**, three wires, and the camera's own power supply.

| Adapter | Camera pad |
|---|---|
| GND | GND (or any metal shield: USB shell, SD slot) |
| RX | TX |
| TX | RX |
| VCC | **leave unconnected** |

1. Prepare the card: `python prepare_sd.py D:` (or double-click `PREPARE_SD.bat`).
   Add `--wifi YourSSID` if the camera has no saved WiFi.
2. Insert the card into the camera while it is off. Close PuTTY and every other serial terminal.
3. First time only: find a good contact. `python recover.py --listen`, touch GND and TX, power the camera on.
   You must see readable text. Red `\x..` codes mean a bad contact, usually GND. Power the camera off again.
4. Start `RECOVER.bat` (or `python recover.py`), read the checklist and type `YES`.
5. Touch all three pads, then power the camera on. Keep holding.
6. **Three rising beeps: let go of the wires.** The camera now works alone. Two low beeps: read the screen.
7. Do **not** power the camera off. A full write takes about 5 to 6 minutes. The PC waits in the background and
   beeps again when the camera has rebooted or appears on the network.

If the camera will join another network than this PC, say so: `python recover.py --net 192.168.1.0/24`.

### What the beeps mean

| Sound | Meaning |
|---|---|
| three rising tones | success of the current phase: first time "let go", second time "done" |
| one short tone | flash compared with the image, identical, rebooting |
| two low tones | problem, read the last message on the screen |

## Afterwards

- Open `http://CAMERA_IP:81` and the stream `rtsp://CAMERA_IP:554/main_ch`.
- Delete `usr.sqsh4` and above all `cam.conf` from the card: it holds the WiFi password in plain text.
- Do not share logs before reading them. A booting camera may print network settings.

## Troubleshooting

| You see | Do this |
|---|---|
| `COM3 not found` | Replug the adapter. Use a data cable, install the CH340/CP210x/FTDI driver. `--port COM5` selects another port. |
| `COM3 is in use` | Close PuTTY. |
| Nothing for 15 s | Camera not powered, no GND, or RX and TX swapped. |
| Red `\x..` characters | Bad GND or TX contact. The baud rate is always 115200 8N1. |
| Adapter drops off USB | Short circuit, or VCC is connected. Fix it; the tool continues by itself. |
| `U-Boot was not stopped` | Adapter TX does not reach camera RX. Power-cycle the camera and try again. |
| `could not load usr.sqsh4` | Card not inserted, not FAT32, or a bad copy. Nothing was written. Run `prepare_sd.py` again. |
| `flash layout not confirmed` | Noisy line, or a different camera (LSC also sells an Ingenic T23N version). Nothing was written. |
| `UNSURE` | The line dropped at the last moment. Leave the camera powered for 10 minutes, then run `recover.py --check`. |
| `FAILED` | The flash would not verify even at 6 MHz. Keep the power on, keep the log. U-Boot is intact. |

### Flashed but not on WiFi

`cam.conf` on the card is used only when the camera has no `/etc/config/cam.conf` yet. An old one wins.
Open `python recover.py --console`, wait for `anyka login:`, log in as `root` and run:

```sh
wpa_cli -iwlan0 status
grep -E 'WIFI_SSID|STATIC_IP' /etc/config/cam.conf
```

To take the settings from the card instead:

```sh
cp /mnt/cam.conf /etc/config/cam.conf && rm -f /etc/config/wpa_supplicant.conf && sync && reboot
```

## Files

| File | Purpose |
|---|---|
| `RECOVER.bat`, `recover.py` | recovery over UART; `--check`, `--listen`, `--console` |
| `PREPARE_SD.bat`, `prepare_sd.py` | copies to the card and reads it back; `--build` puts a new firmware into the kit |
| `card/usr.sqsh4` | the `mtd7` image, exactly 5242880 bytes |
| `sd-only/ht_recover_fw.conf` | header for Method A, if you copy files by hand |
| `kit.json` | version and checksums; the tools refuse to run if they do not match |
| `test_recover.py` | offline tests with a simulated camera |
| `logs/` | one log per run, not in git |
