# First installation from an SD card

For a camera with the original firmware (or after a factory reset).

1. Format a microSD card (up to 32 GB) as FAT32 and copy the **content** of this folder to it.
2. Put your WiFi name and password into `_ak39_factory.ini`, section `[wifi_station]`. This is the only place.
3. Copy `out/mtd7_<commit>.bin` to the card as `mtd7_final.bin` and `out/mtd_update` as `mtd_update`.
   Leave both out if you only want to make a backup first.
4. Insert the card into the camera while it is **off**, then power it on.
5. The camera joins the WiFi, writes the firmware, checks it and restarts. Do not cut the power.
   Afterwards the status LED blinks five times.
6. **Remove the card**, otherwise the installation starts again after the next restart.
7. Open `http://CAMERA_IP:81` (`root` / `LSCActionCam`) and change the password.

Without the two files from step 3 nothing is written. Telnet is then open on port 23 (`root` / `telnet`) and, without
any password, on port 24 (`TELNET=1` in `custom/configs/hack.conf`).

Logs are in `logs/` on the card. They contain details about your network, do not publish them.

`FLASH_NEW_FW.sh` starts the writing by hand when `AUTO_FLASH=0`.
