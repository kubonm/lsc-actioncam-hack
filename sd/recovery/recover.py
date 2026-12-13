#!/usr/bin/env python3
"""LSC camera recovery over UART (Anyka AK3918AV130, U-Boot 2019.10).

    python recover.py            full recovery: touch the pads for ~15 s, then let go
    python recover.py --check    read only: CRC of every partition, writes nothing
    python recover.py --listen   never transmits: use it to find a good GND/TX contact
    python recover.py --console  plain live console (Ctrl+] quits)

How it works: the PC only has to stop U-Boot and type a few short variables. Then the
CAMERA does the rest on its own: it loads the image from the SD card, checks its CRC,
writes mtd7, compares the flash with RAM, retries at a lower SPI clock if needed and
reboots. A beep tells you when the wires can be removed.

Only mtd7 (APP, 0x300000, 5 MB) is ever written. See README.md and TECHNICAL.md.
"""
import argparse, concurrent.futures, ipaddress, json, os, re, socket, sys, time, zlib

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.exit("pyserial is missing. Run:  python -m pip install pyserial")

HERE = os.path.dirname(os.path.abspath(__file__))
APP_OFF, APP_LEN = 0x300000, 0x500000
RAM_IMG, RAM_BACK, RAM_CRC = 0x82000000, 0x83000000, 0x81000000
PARTS = {"DTB": (0x034000, 0x010000), "KERNEL": (0x044000, 0x180000),
         "ROOTFS": (0x1C4000, 0x0FC000), "APP": (APP_OFF, APP_LEN)}
CTRL_C = b"\x03"
TEXT = set(range(32, 127)) | {8, 9, 10, 13, 27}
WATCH_LIMIT = 20 * 60          # a full 5 MB write takes about 5-6 minutes


class Fail(Exception):
    """A step failed, usually a lost contact. Safe to retry."""


class Stop(Exception):
    """Retrying will not help."""


# ---------------------------------------------------------------- the payload
def payload(image, crc):
    """Lines typed into U-Boot. Variables live in RAM only, saveenv is never used.

    This U-Boot has no echo, test, sleep or setexpr. Markers are printed with printenv.
    """
    n = APP_LEN
    return [
        f"mw.l {RAM_CRC + 16:x} {crc:08x}",
        f"setenv rc_load 'mw.b {RAM_IMG:x} 0 10; fatload mmc 0:1 {RAM_IMG:x} {image}; "
        f"crc32 {RAM_IMG:x} {n:x} {RAM_CRC:x}; cmp.l {RAM_CRC:x} {RAM_CRC + 16:x} 1'",
        f"setenv rc_write 'sf update {RAM_IMG:x} {APP_OFF:x} {n:x}; mw.b {RAM_BACK:x} 0 10; "
        f"sf read {RAM_BACK:x} {APP_OFF:x} {n:x}; cmp.l {RAM_IMG:x} {RAM_BACK:x} {n // 4:x}'",
        "setenv rc_m1 'RC-SD-OK'",
        "setenv rc_m2 'RC-SD-BAD'",
        "setenv rc_m3 'RC-VERIFIED'",
        "setenv rc_m4 'RC-FAILED'",
        "setenv rc_try 'if run rc_write; then printenv rc_m3; reset; fi'",
        "setenv rc_all 'for hz in 20000000 12000000 6000000; do sf probe 0 ${hz} 0; run rc_try; done'",
        "setenv rc_go 'if run rc_load; then printenv rc_m1; run rc_all; printenv rc_m4; "
        "else printenv rc_m2; fi'",
    ]


# ---------------------------------------------------------------- output / sound
class Log:
    def __init__(self, path):
        self.f = open(path, "ab")

    def raw(self, data):
        try:                    # a log on a network drive must never disturb the recovery
            self.f.write(data)
            self.f.flush()
        except (OSError, ValueError):
            pass


LOG = None


def say(tag, msg, color=36):
    stamp = time.strftime("%H:%M:%S")
    print(f"\n\x1b[{color}m[{stamp}] [{tag}] {msg}\x1b[0m", flush=True)
    if LOG:                     # tool events belong in the log too, not only camera output
        LOG.raw(f"\n### {stamp} [{tag}] {msg}\n".encode("utf-8", "replace"))


def beep(kind):
    """good = three rising tones, bad = two low tones, tick = one short tone."""
    tones = {"good": [(700, 150), (1000, 150), (1400, 400)], "bad": [(300, 500)] * 2,
             "tick": [(900, 120)]}[kind]
    try:
        import winsound
        for f, ms in tones:
            winsound.Beep(f, ms)
    except Exception:
        print("\a" * len(tones), end="", flush=True)


# ---------------------------------------------------------------- serial link
class Cam:
    def __init__(self, port, opener=None):
        self.want, self.opener = port, opener or serial.Serial
        self.real = opener is None
        self.s = self.prompt = None
        self.good = self.bad = 0

    def open(self, wait=True):
        self.close()
        said = None
        while True:
            port = self.want
            if self.real:
                ports = {p.device: p for p in list_ports.comports()}
                usb = [d for d, p in ports.items() if p.vid]
                if port not in ports and len(usb) == 1:
                    port = usb[0]
            try:
                self.s = self.opener(port, 115200, timeout=0.02, write_timeout=2)
                say("PORT", f"{port} open, 115200 8N1", 32)
                return True
            except serial.SerialException as e:
                if not wait:
                    return False
                busy = "denied" in str(e).lower() or "PermissionError" in str(e)
                msg = (f"{port} is in use - close PuTTY or any other terminal" if busy
                       else f"{port} not found - plug in the USB-UART adapter")
                if msg != said:
                    say("PORT", msg + ". Waiting...", 33)
                    said = msg
                time.sleep(0.5)

    def close(self):
        if self.s:
            try:
                self.s.close()
            except Exception:
                pass
        self.s = None

    def read(self):
        data = self.s.read(self.s.in_waiting or 1)
        if data:
            LOG.raw(data)
            ok = sum(b in TEXT for b in data)
            self.good += ok
            self.bad += len(data) - ok
            out = "".join(chr(b) if b in TEXT else f"\x1b[31m\\x{b:02x}\x1b[0m" for b in data)
            sys.stdout.write(out.replace("\r\n", "\n"))
            sys.stdout.flush()
        return data

    def quiet(self, idle=0.3, limit=5.0):
        buf, start = b"", time.time()
        last = start
        while time.time() - last < idle and time.time() - start < limit:
            d = self.read()
            if d:
                buf += d
                last = time.time()
        return buf.replace(b"\r", b"")

    def signal_hint(self):
        n = self.good + self.bad
        if n >= 20 and self.bad * 5 > n:
            say("SIGNAL", f"only {100 * self.good // n} % readable characters -> bad contact on GND "
                          "or on the camera's TX pad", 31)
        self.good = self.bad = 0

    # ---- bootloader ----
    def sync(self):
        """Hold Ctrl+C until U-Boot shows a stable prompt. Works after power-on and after a dropout."""
        say("WAIT", "Hold GND, RX and TX on the pads. If the camera is OFF, power it on now. "
                    "If it is already at the '=>' prompt, do NOT power-cycle it.")
        buf, rx, tx = b"", 0.0, 0.0
        hint = idle = time.time()
        selfflash = False
        while True:
            now = time.time()
            if now - tx > (0.02 if now - rx < 1 else 0.5):
                self.s.write(CTRL_C)
                tx = now
            d = self.read()
            if d:
                buf = (buf + d.replace(b"\r", b""))[-3000:]
                rx = now
            if b"flash erase start" in buf and not selfflash:
                selfflash = True
                say("WAIT", "The bootloader is flashing from the SD card by itself. DO NOT POWER OFF.", 35)
            if b"Starting kernel" in buf:
                say("BOOT", "U-Boot was not stopped: Ctrl+C did not reach the camera. Check the wire "
                            "adapter TX -> camera RX, then power-cycle the camera.", 33)
                buf = b""
            if re.search(rb"\n([^\n]{0,30}[>#$] ?)[^\n]{0,14}\n\1$", buf):
                if self.confirm():
                    return
                buf = b""
            if now - hint > 3:
                self.signal_hint()
                hint = now
            if now - max(rx, idle) > 15:
                say("WAIT", "Nothing received for 15 s. Is the camera powered? GND connected? Camera TX must go "
                            "to adapter RX; if it stays silent, swap RX and TX.", 33)
                idle = now

    def confirm(self):
        self.quiet()
        seen = []
        for _ in range(2):
            self.s.write(CTRL_C)        # never Enter: U-Boot would repeat the last command
            seen.append(self.quiet().split(b"\n")[-1])
        if not seen[0] or seen[0] != seen[1]:
            return False
        self.prompt = seen[0]
        try:
            if "U-Boot" in self.cmd("version"):
                say("OK", "Bootloader stopped", 32)
                return True
        except Fail:
            return False
        say("BOOT", "This is the Linux shell, not the bootloader. Power-cycle the camera.", 33)
        return False

    def type_line(self, line):
        """Type without Enter and compare the echo. Nothing garbled is ever executed."""
        for _ in range(6):
            self.quiet(0.1, 2)
            self.s.write(line.encode())
            if self.quiet(0.2, 3).replace(b"\n", b"") == line.encode():
                return
            say("TX", "echo differs, line not executed, retrying", 33)
            self.s.write(CTRL_C)
            self.quiet()
        raise Fail(f"cannot transmit without errors: {line[:40]}")

    def cmd(self, line, timeout=15.0):
        self.type_line(line)
        self.s.write(b"\r")
        buf, end = b"", time.time() + timeout
        while time.time() < end:
            buf += self.read().replace(b"\r", b"")
            if buf.endswith(b"\n" + self.prompt):
                return buf[:-len(self.prompt)].decode("latin1")
        raise Fail(f"no answer within {timeout:.0f} s: {line[:40]}")

    def step(self, name, fn, tries=15):
        for i in range(1, tries + 1):
            try:
                say("STEP", name + (f" (attempt {i})" if i > 1 else ""))
                if self.s is None:
                    self.open()
                if self.prompt is None:
                    self.sync()
                return fn()
            except (Fail, serial.SerialException, OSError) as e:
                say("ERROR", f"{type(e).__name__}: {e}", 31)
                self.signal_hint()
                self.prompt = None
                if not isinstance(e, Fail):
                    self.close()
                    say("PORT", "The adapter dropped off USB. Check for a short circuit and that VCC is "
                                "NOT connected.", 33)
        raise Stop(f"{name}: failed {tries} times")


# ---------------------------------------------------------------- network check
def rtsp_ok(ip, timeout=4):
    try:
        with socket.create_connection((ip, 554), timeout) as c:
            c.settimeout(timeout)
            c.sendall(f"DESCRIBE rtsp://{ip}:554/main_ch RTSP/1.0\r\nCSeq: 1\r\n"
                      "Accept: application/sdp\r\n\r\n".encode())
            return c.recv(64).startswith(b"RTSP/1.0 200")
    except OSError:
        return False


def port_open(ip, port, timeout=1.5):
    try:
        socket.create_connection((ip, port), timeout).close()
        return True
    except OSError:
        return False


def default_nets():
    nets = set()
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))         # no packet is sent, this only selects the interface
        nets.add(str(ipaddress.ip_network(s.getsockname()[0] + "/24", strict=False)))
        s.close()
    except OSError:
        pass
    return sorted(nets)


def find_cams(nets):
    """Addresses with the camera WebUI (81) open and a working RTSP stream (554)."""
    ips = [str(h) for n in nets for h in ipaddress.ip_network(n, strict=False).hosts()]
    with concurrent.futures.ThreadPoolExecutor(128) as ex:
        web = [ip for ip, ok in zip(ips, ex.map(lambda i: port_open(i, 81), ips)) if ok]
        return {ip for ip, ok in zip(web, ex.map(rtsp_ok, web)) if ok}


# ---------------------------------------------------------------- recovery
def arm(cam, kit):
    """Runs with the wires held. Returns once the camera works on its own."""
    if "@0x300000(APP)" not in cam.cmd("printenv mtdparts"):
        raise Fail("flash layout not confirmed: no APP partition at 0x300000 (wrong camera or noisy line)")
    if "total 8 MiB" not in cam.cmd("sf probe 0 20000000 0"):
        raise Fail("8 MiB SPI flash not confirmed")
    for line in payload(kit["image"], int(kit["crc32"], 16)):
        cam.cmd(line)
        m = re.match(r"setenv (\w+) '(.*)'$", line)
        if m and f"\n{m[1]}={m[2]}\n" not in cam.cmd(f"printenv {m[1]}"):
            raise Fail(f"{m[1]} was not stored correctly")      # e.g. a line length limit
    cam.type_line("run rc_go")
    cam.s.write(b"\r")
    # From here on NOTHING may be sent: a stray Ctrl+C could abort the camera's script.
    buf, end = "", time.time() + 45
    try:
        while time.time() < end:
            buf += cam.read().decode("latin1")
            if "RC-SD-BAD" in buf:
                raise Stop(f"the camera could not load {kit['image']} from the SD card, or its CRC is wrong. "
                           "Nothing was written. Check the card (prepare_sd.py) and that it is inserted.")
            if "RC-SD-OK" in buf:
                return True, buf        # buf may already hold the result, watch() needs it
    except (serial.SerialException, OSError):
        cam.close()
    return False, buf   # started, but the confirmation was not seen


def watch(cam, nets, before, limit=WATCH_LIMIT, buf=""):
    """Listen only. Success = verified flash seen on UART, or a new camera on the network."""
    start = last_scan = last_note = time.time()
    verified = failed = False
    while time.time() - start < limit:
        if cam.s is None:
            cam.open(wait=False)
        try:
            if cam.s:
                buf = (buf + cam.read().decode("latin1"))[-4000:]
            else:
                time.sleep(0.2)
        except (serial.SerialException, OSError):
            cam.close()
        if "RC-VERIFIED" in buf and not verified:
            verified, buf = True, ""
            beep("tick")
            say("OK", "The camera compared flash and image: identical. It is rebooting now.", 32)
            if not nets:
                return "verified", None
            start = time.time() - limit + 300       # up to 5 more minutes for WiFi
        if "RC-FAILED" in buf:
            failed = True
            break
        now = time.time()
        if nets and now - last_scan > 20:
            new = find_cams(nets) - before
            last_scan = time.time()
            if new:
                return "online", sorted(new)
        if now - last_note > 30 and not verified:
            say("FLASHING", f"{int(now - start)} s elapsed, a full write takes about 5-6 min. DO NOT POWER OFF. "
                            "The wires are not needed.", 35)
            last_note = now
    return ("failed" if failed else "verified" if verified else "unknown"), None


def recover(cam, kit, nets, ask=input, limit=WATCH_LIMIT):
    print(f"""
  This overwrites mtd7 of the connected camera with firmware {kit['version']}.

  Before you continue:
    - SD card made with prepare_sd.py is in the camera
    - camera has its OWN power supply and is switched OFF
    - adapter is set to 3.3 V, its VCC pin is NOT connected
    - GND, RX and TX are ready to touch the pads (crossed: RX-TX, TX-RX)
    - speakers are on: three rising beeps = you can let go
""")
    if ask("  Type YES to continue: ").strip().upper() != "YES":
        say("END", "Cancelled, nothing was written.", 33)
        return 0
    before = set()
    if nets:
        say("NET", f"Remembering cameras that are already online in {', '.join(nets)}...")
        before = find_cams(nets)
        print("  already online:", ", ".join(sorted(before)) or "none")
    confirmed, seen = cam.step("Arm the camera (hold the wires)", lambda: arm(cam, kit))
    if confirmed:
        beep("good")
        say("LET GO", "The image is loaded and its CRC is correct. You can remove the wires now, cleanly and one "
                      "by one, without shorting anything. DO NOT POWER OFF THE CAMERA.", 32)
    else:
        beep("bad")
        say("UNSURE", "Recovery was started, but the line dropped before the SD card check was seen. Leave the "
                      "camera powered and wait. If it is not online in 10 minutes, run this again.", 33)
    state, ips = watch(cam, nets, before, limit, seen)
    if state == "online":
        beep("good")
        say("DONE", "Camera is online: " + ", ".join(f"http://{i}:81  rtsp://{i}:554/main_ch" for i in ips), 32)
        return 0
    if state == "verified":
        beep("good")
        say("DONE", "Flash verified and camera rebooted." + ("" if not nets else
            " It did not appear on the network: see 'Flashed but not on WiFi' in README.md."), 32)
        return 0
    beep("bad")
    if state == "failed":
        say("FAILED", "The flash differs from the image even at 6 MHz. Leave the camera powered and send the log. "
                      "The bootloader is intact.", 31)
    else:
        say("UNKNOWN", "No result seen. This is normal if the wires are off and the camera joined another subnet "
                       "(use --net). To be sure, run: python recover.py --check", 33)
    return 1


# ---------------------------------------------------------------- other modes
def check(cam, kit):
    rows, bad = [], False

    def part_crc(off, size):
        cam.cmd("sf probe 0 20000000 0")
        cam.cmd(f"mw.b {RAM_BACK:x} 5a 10")         # never checksum stale RAM
        cam.cmd(f"sf read {RAM_BACK:x} {off:x} {size:x}", 90)
        m = re.search(r"==>\s*([0-9a-f]{8})\b", cam.cmd(f"crc32 {RAM_BACK:x} {size:x}", 30))
        if not m:
            raise Fail("unreadable crc32 output")
        return m.group(1)

    for n, (off, size) in PARTS.items():
        got = cam.step(f"Read {n}", lambda o=off, s=size: part_crc(o, s))
        known = [kit["crc32"]] if n == "APP" else kit["known_good"].get(n, [])
        bad |= got not in known
        rows.append(f"  {n:7} {got}  " + ("OK" if got in known else f"UNKNOWN (known good: {', '.join(known)})"))
    say("RESULT", "Nothing was written.\n" + "\n".join(rows), 33 if bad else 32)
    return 0


def passive(cam, transmit):
    if transmit:
        import msvcrt
    say("LIVE", "Live console, Ctrl+] quits." if transmit else
        "Listening only. Touch GND and camera TX -> adapter RX, then power the camera on. Ctrl+C quits.")
    hint = time.time()
    while True:
        try:
            if cam.s is None:
                cam.open()
            cam.read()
            while transmit and msvcrt.kbhit():
                k = msvcrt.getwch()
                if k == "\x1d":
                    return 0
                if k in "\x00\xe0":
                    msvcrt.getwch()
                else:
                    cam.s.write(k.encode("utf-8"))
            if time.time() - hint > 3:
                cam.signal_hint()
                hint = time.time()
        except (serial.SerialException, OSError) as e:
            say("PORT", f"adapter dropped off USB: {e}", 31)
            cam.close()


def load_kit():
    with open(os.path.join(HERE, "kit.json"), encoding="utf-8") as f:
        kit = json.load(f)
    with open(os.path.join(HERE, "card", kit["image"]), "rb") as f:
        data = f.read()
    if len(data) != APP_LEN or f"{zlib.crc32(data):08x}" != kit["crc32"]:
        raise Stop("card/ does not match kit.json. Rebuild the kit: prepare_sd.py --build IMAGE --version X")
    return kit


def main():
    global LOG
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="read only, CRC of every partition")
    mode.add_argument("--listen", action="store_true", help="never transmits")
    mode.add_argument("--console", action="store_true", help="live console")
    ap.add_argument("--port", default="COM3", help="default COM3; a single other USB adapter is used automatically")
    ap.add_argument("--net", action="append", metavar="CIDR",
                    help="network where the camera will appear, e.g. 192.168.1.0/24 (repeatable; default: this PC's /24)")
    ap.add_argument("--no-net", action="store_true", help="do not look for the camera on the network")
    a = ap.parse_args()
    os.system("")                               # enables colours in the Windows console
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    os.makedirs(os.path.join(HERE, "logs"), exist_ok=True)
    path = os.path.join(HERE, "logs", time.strftime("recover_%Y%m%d_%H%M%S.log"))
    LOG = Log(path)
    say("LOG", path)
    cam = Cam(a.port)
    try:
        kit = load_kit()
        if a.listen or a.console:
            return passive(cam, a.console)
        if a.check:
            return check(cam, kit)
        return recover(cam, kit, [] if a.no_net else a.net or default_nets())
    except KeyboardInterrupt:
        say("END", "Stopped on the PC. If the camera was already flashing it continues by itself: leave it powered "
                   "for 10 minutes.", 33)
        return 1
    except Stop as e:
        beep("bad")
        say("STOP", str(e), 31)
        return 1
    finally:
        cam.close()


if __name__ == "__main__":
    sys.exit(main())
