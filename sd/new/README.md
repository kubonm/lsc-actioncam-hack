# First installation from an SD card

For a camera with the original firmware (or after a factory reset). Other models are refused, see the list of
supported cameras in the main README.

1. Format a microSD card (up to 32 GB) as FAT32 and copy the **content** of this folder (or of
   `new-camera-sd-card_<version>.zip`) to it.
2. Put your WiFi name and password into `_ak39_factory.ini`, section `[wifi_station]`. This is the only place.
3. The zip contains our part of the firmware (`kit/`). The camera puts it together with its own original firmware and
   writes the result only if it is byte for byte the released one. Built an image yourself? Copy
   `out/mtd7_<commit>.bin` to the card as `mtd7.bin` and `out/mtd_update` as `mtd_update`, it is then used instead.
   Without `kit/` and without these files the camera only makes a backup. (That backup has an `mtd7.bin` too, the
   original firmware. Leave it in `backup/`.)
4. Insert the card into the camera while it is **off**, then power it on.
5. The camera joins the WiFi, saves its whole flash to `backup/` on the card, puts the firmware together, writes it,
   checks it and restarts. With `mtd7.bin` on the card (your own build) this takes a few minutes, building the
   firmware on the camera takes longer. Do not cut the power. The LED is on, then blinks, the camera restarts and chimes.
6. **Done** when you hear **three ding-dongs** and the status LED blinks five times.
7. Remove the card. Left in, it does nothing any more: the card stops as soon as it sees our firmware.
8. Copy `backup/` from the card to your computer. It is the only way back to the original firmware. Do not publish it,
   `mtd6.bin` contains your WiFi password.
9. Open `http://CAMERA_IP:81` (`root` / `LSCActionCam`) and change the password. Later updates need no card: the WebUI
   offers them under *System*.

No five blinks after 20 minutes? Look into `logs/autoflash.*.log` on the card.

As long as our firmware is not installed, telnet is open on port 23 (`root` / `telnet`) and, without
any password, on port 24 (`TELNET=1` in `custom/configs/hack.conf`).

Logs are in `logs/` on the card. They contain details about your network, do not publish them.

`FLASH_NEW_FW.sh` starts the writing by hand when `AUTO_FLASH=0`.
