#!/usr/bin/env python3
"""Prepare and verify the recovery SD card.

    python prepare_sd.py D:                     card for recover.py (UART method)
    python prepare_sd.py D: --sd-only           card that the bootloader writes by itself, no UART
    python prepare_sd.py D: --wifi MySSID       also write cam.conf (asks for the password)
    python prepare_sd.py --build IMG --version b301368     put a new mtd7 image into this kit

The card must already be FAT32. Nothing is formatted and no unrelated file is deleted.
"""
import argparse, ctypes, getpass, hashlib, json, os, re, struct, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
APP_LEN = 0x500000
IMAGE, CONF = "usr.sqsh4", "ht_recover_fw.conf"     # names are fixed inside U-Boot
KNOWN_GOOD = {"DTB": ["9a415927"], "KERNEL": ["217b6334"], "ROOTFS": ["1f322951", "8425b5b1"]}


def die(msg):
    sys.exit(f"ERROR: {msg}")


def make_conf(version):
    """80-byte header read by U-Boot. type=100 selects usr.sqsh4 only, so only mtd7 is flashed."""
    v = version.encode("ascii")
    if not 1 <= len(v) <= 15:
        die("version must have 1 to 15 characters")
    conf = struct.pack("<8s5I36s16s", b"HT_FW", 100, 0, 0, APP_LEN, 0, b"", v)
    assert len(conf) == 0x50
    return conf


def read_image(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) != APP_LEN:
        die(f"{path}: size is {len(data)}, must be exactly {APP_LEN}")
    used = struct.unpack_from("<Q", data, 40)[0]
    if data[:4] != b"hsqs" or not 0 < used <= APP_LEN:
        die(f"{path}: not a valid squashfs image")
    return data


def kit_info(data, version):
    return {"version": version, "image": IMAGE, "size": len(data), "crc32": f"{zlib.crc32(data):08x}",
            "md5": hashlib.md5(data).hexdigest(), "known_good": KNOWN_GOOD}


def build(path, version):
    data = read_image(path)
    for d in ("card", "sd-only"):
        os.makedirs(os.path.join(HERE, d), exist_ok=True)
    with open(os.path.join(HERE, "card", IMAGE), "wb") as f:
        f.write(data)
    with open(os.path.join(HERE, "sd-only", CONF), "wb") as f:
        f.write(make_conf(version))
    kit = kit_info(data, version)
    with open(os.path.join(HERE, "kit.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(kit, f, indent=2)
        f.write("\n")
    print(f"Kit now contains {version}: crc32 {kit['crc32']}  md5 {kit['md5']}")


def check_drive(root):
    if os.name != "nt":
        return
    k = ctypes.windll.kernel32
    if k.GetDriveTypeW(root) != 2:
        die(f"{root} is not a removable drive")
    fs = ctypes.create_unicode_buffer(32)
    if not k.GetVolumeInformationW(root, None, 0, None, None, None, fs, 32):
        die(f"cannot read {root}. Is the card inserted?")
    if fs.value != "FAT32":
        die(f"{root} is {fs.value}; U-Boot needs FAT32. Format it yourself, then run this again.")


def put(root, name, data):
    path = os.path.join(root, name)
    with open(path, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    with open(path, "rb") as f:
        if f.read() != data:
            die(f"{name}: what was read back from the card differs. Use another card.")
    print(f"  written and verified: {name} ({len(data)} bytes)")


def cam_conf(ssid, password):
    for s in (ssid, password):
        if re.search(r'["\\$`\r\n]', s):
            die('SSID and password must not contain " \\ $ ` (cam.conf is a shell file)')
    return ("HOSTNAME=lscactioncam\nTIMEZONE=CET-1CEST,M3.5.0,M10.5.0/3\n"
            f'WIFI_SSID="{ssid}"\nWIFI_PASS="{password}"\n'
            "STATIC_IP=\nDNS_FALLBACK=1.1.1.1\nMDNS_ENABLE=1\nONVIF_ENABLE=1\n"
            "MQTT_BROKER=\nMQTT_PORT=1883\nMQTT_TOPIC=lsccam\nMQTT_USER=\nMQTT_PASS=\n").encode()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("drive", nargs="?", help="SD card drive, e.g. D:")
    ap.add_argument("--sd-only", action="store_true", help="the bootloader writes the firmware at power-on, no UART")
    ap.add_argument("--wifi", metavar="SSID", help="write cam.conf for a camera without saved WiFi")
    ap.add_argument("--build", metavar="IMG")
    ap.add_argument("--version")
    a = ap.parse_args()
    if a.build:
        if not a.version:
            die("--build needs --version")
        return build(a.build, a.version)
    if not a.drive:
        ap.error("give the SD card drive, e.g. D:")
    root = a.drive.rstrip("\\/") + os.sep
    check_drive(root)
    with open(os.path.join(HERE, "kit.json"), encoding="utf-8") as f:
        kit = json.load(f)
    data = read_image(os.path.join(HERE, "card", IMAGE))
    if f"{zlib.crc32(data):08x}" != kit["crc32"]:
        die("card/usr.sqsh4 does not match kit.json")
    print(f"Firmware {kit['version']} -> {root}")
    put(root, IMAGE, data)
    conf = os.path.join(root, CONF)
    if a.sd_only:
        # U-Boot skips a version it has already flashed, so every prepared card gets a unique one.
        put(root, CONF, make_conf(f"{kit['version'][:7]}-{int(time.time() // 60) & 0xFFFFFFF:07x}"))
    elif os.path.exists(conf):
        os.replace(conf, conf + ".off")
        print(f"  {CONF} renamed to .off, otherwise U-Boot would flash by itself before the UART prompt")
    if a.wifi:
        put(root, "cam.conf", cam_conf(a.wifi, getpass.getpass(f"Password for {a.wifi}: ")))
        print("  cam.conf holds the WiFi password in plain text. Delete it from the card after recovery.")
    for old in ("DO_RECOVER", "update.tar"):
        if os.path.exists(os.path.join(root, old)):
            print(f"  note: {old} on the card is not used by this method")
    print("Done. Eject the card safely, then insert it into the camera while it is OFF.")


if __name__ == "__main__":
    main()
