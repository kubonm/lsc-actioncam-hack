# Technical notes and lessons learned

Based on the real recovery of cam1 on 2026-12-12. Each finding says how it is known:
**[measured]** on the real camera, **[code]** read from scripts or the disassembled bootloader, **[inferred]** a conclusion.

## 1. Hardware and flash map

Anyka AK3918AV130, 64 MB RAM, SPI NOR XM25QH64D 8 MB, 4 KB erase blocks, U-Boot 2019.10, Linux 4.4.302.
UART0: 115200 8N1, 3.3 V. Stop U-Boot with **Ctrl+C** during `Hit CTRL+C to stop autoboot` (1 s). Prompt `=> `. [measured]

| mtd | Name | Offset | Size | Known good CRC32 |
|---|---|---|---|---|
| 0 | UBOOT | 0x000000 | 0x032000 | never touch |
| 1, 2 | ENV, ENVBK | 0x032000, 0x033000 | 0x1000 each | never touch |
| 3 | DTB | 0x034000 | 0x010000 | `9a415927` |
| 4 | KERNEL | 0x044000 | 0x180000 | `217b6334` |
| 5 | ROOTFS | 0x1c4000 | 0x0fc000 | `1f322951` (cam1), `8425b5b1` (cam2) |
| 6 | CONFIG | 0x2c0000 | 0x040000 | per camera, never touch |
| 7 | APP | 0x300000 | 0x500000 | see `kit.json` |

The two ROOTFS versions differ only in `etc/inittab`. [measured]

Reference for the same board: https://github.com/berobloom/LSC-1080p-Anyka-Decloud (`docs/FLASHING.md`).

## 2. What happened to cam1

- Boot log: `mount: mounting /dev/mtdblock7 on /usr failed: Invalid argument`. Kernel, rootfs and U-Boot were fine. [measured]
- DTB, KERNEL and ROOTFS matched known good CRCs. Only `mtd7` was bad (`0bad07aa`). [measured]
- `sf update` skipped 2592768 bytes and wrote 2650112 bytes in 163 s. The first ~47 % were already identical to
  `b301368`. [measured]
- So an earlier write of `b301368` probably stopped about halfway, for example by a power loss or reboot during an
  update. [inferred] Nobody has confirmed it.
- After the write the flash read back as `de714750`, identical to the image, and the camera joined WiFi. [measured]

## 3. Why the old SD recovery cannot work

Two failsafes were documented as "works in 99 % of cases". Both are broken for a dead `mtd7`:

1. **`update.tar` via `/etc/init.d/system_recover.sh` (rootfs).** It loads the SD drivers from `/lib/modules`, but that
   directory is empty. The drivers (`mmc_core.ko`, `mmc_block.ko`, `ak_mci.ko`) exist only in `/usr/modules`, which is
   `mtd7` itself. The real log shows `insmod: can't open '/lib/modules/mmc_core.ko'`, then
   `can not find recover file`. [measured]
2. **`DO_RECOVER` in `/usr/sbin/main.sh`.** If `mtd7` does not mount, the script does not exist. If it does mount, the
   check runs at the top of the file, before the SD drivers are loaded around line 72, so the card cannot be mounted
   yet. [code]

## 4. Built-in SD flashing in U-Boot (Method A)

Every boot prints `Unable to read file ht_recover_fw.conf`. The function was disassembled from the `mtd0` backup
(file offset 0x600 = address 0x80e00000). [code]

Header, 80 bytes, little endian:

| Offset | Type | Meaning |
|---|---|---|
| 0x00 | char[8] | magic `HT_FW` |
| 0x08 | u32 | decimal digits select files: ones = `uImage`, tens = `root.sqsh4`, hundreds = `usr.sqsh4`. **100 = mtd7 only** |
| 0x0c, 0x10, 0x14 | u32 | exact sizes of kernel, rootfs, usr |
| 0x18 | u32 | 1 = also compare `ht_fw_bundle` |
| 0x1c | char[36] | bundle name |
| 0x40 | char[16] | version, at most 15 characters |

Flow: read header, compare version with env `ht_fw_version` (same = skip), load the file to 0x82000000, erase the
partition, write it, and after `usr.sqsh4` set `ht_fw_version` and **save the environment**.

Risks: the SPI clock is 80 MHz, there is no read-back, and erase plus bulk write is the combination the reference
project reports as silently corrupting. So compare `md5sum /dev/mtd7` after the camera is back.

**Reported to work** by the OpenLSC project on a 3215672.3 (U-Boot `2019.10.0-V4.0.27`): three times with the vendor
image, once with their own one, and once on an APP whose first block and second half had been erased on purpose. Read
back afterwards, the flash was identical each time. Details: `docs/manual/flash-and-restore.md` in openlsc/firmware.
Not repeated by us yet. `service.sh` (`check_del_recover_file`) deletes the header from the card when the firmware runs.

## 5. How Method B works without holding the wires

The payload uses `setenv`, `printenv`, `run`, `mw`, `fatload`, `crc32` (stores its result in RAM), `cmp.l` (returns an
error on a difference), `sf`, `reset` and the hush keywords `if`/`for`. All of them are in the command and keyword tables
of the `mtd0` backup. [code] The exact lines are in `payload()` in `recover.py`.

**This U-Boot has no `echo`, `test`, `sleep` or `setexpr`.** Status markers are therefore variables shown with
`printenv`. `test_recover.py` contains the real command table and rejects everything else. Every variable is read back
and compared before the script is started.

```
load image -> CRC equals kit.json?  no: RC-SD-BAD, nothing written
for SPI clock 20, 12, 6 MHz:
    sf update -> sf read -> compare with RAM
    identical: RC-VERIFIED, reset
RC-FAILED, stay in U-Boot
```

Variables are set in RAM only (`saveenv` is never used), so a power cycle removes every trace.

Status: `fatload`, `crc32`, `sf probe/update/read`, `mw.b`, `printenv` and `reset` were used on cam1. `cmp.l`, `run`,
`setenv` and `if`/`for` have not been run on a camera yet. The **combined script has passed only offline tests** so far. A safe first test on a healthy camera with the same firmware: `sf update` then skips every block and writes 0 bytes.

## 6. Mistakes made, and what prevents them now

| What went wrong | Lesson | Now |
|---|---|---|
| The newest image in `sd/` was treated as the newest firmware. cam2 and cam3 already ran `b301368`. | Compare with `git log` and with the running cameras first. | `kit.json` holds version and CRC; the tools refuse a mismatch. |
| The recovery plan first included all partitions. | Only `mtd7` is ever rewritten. | No other offset can be written by `recover.py`; a test enforces it. |
| The first attempt had no GND wire planned. | Without common ground there is only garbage. | Checklist, `--listen`, signal quality hint. |
| The first run returned garbage and the USB adapter dropped off. | Handheld contacts fail; tools must survive it. | Automatic reconnect, every line echo-checked before it is executed. |
| "Press Enter to stop U-Boot" was wrong. | This U-Boot wants Ctrl+C. Enter would also repeat the last command. | Only Ctrl+C is sent while synchronising. |
| PuTTY held the COM port. | One program per port. | A clear message, then waiting. |
| A hidden background script gave the user nothing to look at. | The person holding the wires needs live output. | Live output, sounds, one log per run. |
| Confirmation prompts appeared while both hands held wires. | Ask before the wires are touched. | One `YES` at the start. |
| A fixed 5 minute timeout, and a guess of "10 to 15 more minutes". The write took 163 s. | Do not guess durations and do not time out a running write. | The PC never interferes with a write. |
| After a lost line the tool said "power on the camera" and sent Ctrl+C during recovery. | Dangerous advice while flash is being written. | Nothing is transmitted after `run rc_go`; every message says not to power off. |
| Script messages were missing from the log, so the cause of two retries stayed unknown. | Log the tool's own events too. | `###` lines in every log. |
| A contradictory network guess: the camera got an address from another subnet than expected. | Do not assume the subnet. | `--net` can be repeated; new cameras are found by comparing before and after. |
| RTSP seemed closed in a fast port scan right after boot, then worked. | One failed probe is not a fault. | Detection repeats every 20 s. |
| The network drive with the project vanished for a moment while files were being written. | A failed log write must not look like a lost adapter. | Log errors are ignored; for a real recovery copy this folder to a local disk. |
| The first version of the autonomous script used `echo`, which this U-Boot does not have. The offline tests passed, because the simulated camera had it. | A simulator proves nothing about commands it invents. | The simulator uses the command table of the real bootloader. |
| The guides promised an SD recovery nobody had tested on a dead `mtd7`. | Mark what is tested and what is not. | This file does. |

## 7. Open items

1. Try Method A on a real camera with a dead `mtd7`.
2. Run Method B's autonomous script once on a healthy camera, then on a dead one.
3. `DO_RECOVER` check: fixed in `e9eeb90` (`build/patches/<vendor version>/main.sh.patch`, 2026-12-12). The function was run on cam2 with a real
   card in dry-run mode. A real `DO_RECOVER` card at power-on has not been tried. It still cannot help when `mtd7` does
   not mount.
4. Find out how the write on cam1 was interrupted.
