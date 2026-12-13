#!/usr/bin/env python3
"""Offline tests: a fake camera with a small U-Boot shell behind a fake serial port.

    python test_recover.py

This proves the logic, not the hardware. No camera, adapter or network is touched.
"""
import io, os, random, re, struct, sys, tempfile, time, zlib
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import recover as R
import prepare_sd as P
from serial import SerialException

KIT = R.load_kit()
IMG = open(os.path.join(R.HERE, "card", KIT["image"]), "rb").read()
_quiet = R.Cam.quiet
R.Cam.quiet = lambda s, idle=0.3, limit=5.0: _quiet(s, min(idle, 0.004), limit)
R.beep = lambda k: BEEPS.append(k)
BEEPS = []


# The complete command table of the real U-Boot (mtd0 backup, 0x80e2933c) with its argument limits.
# Anything else is an unknown command there, so it is one here too. Note: no echo, test or sleep.
COMMANDS = dict(base=2, bootm=16, cmp=4, cp=4, crc32=4, env=16, fatinfo=3, fatload=7, fatls=4, fstype=4, go=16,
                help=16, load=7, loadb=3, loadx=3, loady=3, ls=4, md=3, mm=2, mmc=29, mmcinfo=1, mtdparts=6, mw=4,
                nm=2, printenv=16, reset=1, run=16, saveenv=1, setenv=16, sf=5, version=1)


class Reset(Exception):
    pass


class FakeCam:
    """Serial port object and camera in one."""

    def __init__(s, noise=0.0, card=IMG, bad_hz=(), drop_after=None, cut_after=None, linux=False, layout=True):
        s.out, s.line, s.env = bytearray(), b"", {}
        s.env["mtdparts"] = "spi-nor:5120K@0x300000(APP)" if layout else "jz_sfc:256k(boot),-(all)"
        s.state, s.n, s.noise, s.card = ("linux" if linux else "boot"), 0, noise, card
        s.bad_hz, s.drop_after, s.cut_after = bad_hz, drop_after, cut_after
        s.ram, s.flash, s.hz = bytearray(0x3000000), bytearray(b"\xff" * R.APP_LEN), 0
        s.writes, s.lines, s.cut, s.armed, s.sent_after_arm, s.opens, s.sent = [], 0, False, False, b"", 0, 0

    # --- serial side ---
    def __call__(s, *a, **k): s.opens += 1; return s
    def close(s): pass
    @property
    def in_waiting(s): return min(len(s.out), 4096)
    def read(s, n):
        if not s.out: time.sleep(0.0005)
        d = bytes(s.out[:n]); del s.out[:n]; return d

    def write(s, data):
        s.sent += len(data)
        if s.armed: s.sent_after_arm += data
        for b in data:
            if s.state == "boot":
                s.n += 1
                if s.n == 4: s.out += b"\r\nU-Boot 2019.10.0\r\nHit CTRL+C to stop autoboot:  1 "
                if s.n == 8: s.state = "uboot"; s.out += b"\r\n=> "
            elif s.state == "linux":
                s.n += 1; s.out += b"^C\r\n/ # " if b == 3 else bytes([b])
                if b == 13: s.out += b"\r\nnot found\r\n/ # "
                if s.n > 60: s.state, s.n = "boot", 0
            elif b == 3: s.line = b""; s.out += b"<INTERRUPT>\r\n=> "
            elif b == 13: s.enter()
            else:
                if random.random() < s.noise: b ^= 1
                s.line += bytes([b]); s.out += bytes([b])

    def enter(s):
        line, s.line = s.line.decode("latin1"), b""
        s.lines += 1; s.say("")
        if line == "run rc_go": s.armed = True
        try: s.shell(line)
        except Reset: s.say("resetting ...\r\n\r\nU-Boot 2019.10.0\r\nStarting kernel ..."); s.state = "booted"; return
        s.out += b"" if s.cut else b"=> "
        if s.drop_after == s.lines: s.drop_after = None; raise SerialException("simulated USB dropout")

    def say(s, t):
        if not s.cut: s.out += t.encode() + b"\r\n"
        if s.armed and s.cut_after and s.cut_after in t: s.cut = True       # wires removed here

    # --- shell side: ; quotes ${var} if/then/else/fi for/do/done run ---
    def shell(s, text):
        parts = [p.strip() for p in re.findall(r"(?:'[^']*'|[^;'])+", text)]
        toks = []
        for p in parts:
            while (m := re.match(r"(then|else|do|if|fi|done)\b\s*", p)): toks.append(m[1]); p = p[m.end():]
            if p: toks.append(p)
        rc, i = s.block(toks, 0, ()); assert i == len(toks), toks
        return rc

    def block(s, t, i, stop, run=True):
        rc = 0
        while i < len(t) and t[i] not in stop:
            if t[i] == "if":
                c, i = s.block(t, i + 1, ("then",), run)
                r1, i = s.block(t, i + 1, ("else", "fi"), run and c == 0)
                r2 = 0
                if t[i] == "else": r2, i = s.block(t, i + 1, ("fi",), run and c != 0)
                rc = r1 if c == 0 else r2; i += 1
            elif t[i].startswith("for "):
                var, vals = re.match(r"for (\w+) in (.*)", t[i]).groups(); assert t[i + 1] == "do"
                for v in vals.split():
                    if run: s.env[var] = v
                    rc, j = s.block(t, i + 2, ("done",), run)
                i = j + 1
            else:
                if run: rc = s.command(t[i])
                i += 1
        return rc, i

    def command(s, c):
        name = c.split()[0].split(".")[0]
        if name not in COMMANDS: s.say(f"Unknown command '{name}' - try 'help'"); return 1
        if "'" not in c and len(c.split()) > COMMANDS[name]: s.say("Usage:"); return 1
        m = re.match(r"setenv (\w+) '([^']*)'$", c)
        if m: s.env[m[1]] = m[2]; return 0
        a = re.sub(r"\$\{(\w+)\}", lambda m: s.env[m[1]], c).split(); h = lambda k: int(a[k], 16) - 0x80000000
        if a[0] == "run": return 1 if s.shell(s.env[a[1]]) else 0
        if a[0] == "reset": raise Reset
        if a[0] == "version": s.say("U-Boot 2019.10.0-V4.0.27"); return 0
        if a[0] == "printenv": s.say(f"{a[1]}={s.env[a[1]]}"); return 0
        if a[0] == "mw.b": s.ram[h(1):h(1) + int(a[3], 16)] = bytes([int(a[2], 16)]) * int(a[3], 16); return 0
        if a[0] == "mw.l": struct.pack_into("<I", s.ram, h(1), int(a[2], 16)); return 0
        if a[0] == "fatload":
            assert a[1:3] == ["mmc", "0:1"]
            if s.card is None: s.say("** Unable to read file **"); return 1
            s.ram[h(3):h(3) + len(s.card)] = s.card; s.say(f"{len(s.card)} bytes read"); return 0
        if a[0] == "crc32":
            v = zlib.crc32(s.ram[h(1):h(1) + int(a[2], 16)]); s.say(f"CRC32 for x ... y ==> {v:08x}")
            if len(a) > 3: struct.pack_into("<I", s.ram, h(3), v)
            return 0
        if a[0] == "cmp.l":
            n = int(a[3], 16) * 4; same = s.ram[h(1):h(1) + n] == s.ram[h(2):h(2) + n]
            s.say("Total of N word(s) were the same"); return 0 if same else 1
        if a[:2] == ["sf", "probe"]: s.hz = int(a[3]); s.say("SF: Detected XM25QH64D, total 8 MiB"); return 0
        off, n = int(a[3], 16), int(a[4], 16); assert a[0] == "sf"
        if a[1] == "read":
            s.ram[h(2):h(2) + n] = s.flash if off == R.APP_OFF and n == R.APP_LEN else b"\x11" * n; return 0
        assert a[1] == "update" and (off, n) == (R.APP_OFF, R.APP_LEN), c       # anything but mtd7 is a failure
        s.writes.append(s.hz); s.say("Updating, 50% 30000 B/s"); s.flash[:] = s.ram[h(2):h(2) + n]
        if s.hz in s.bad_hz: s.flash[4096] ^= 1
        return 0


def go(ans="YES", nets=(), limit=2.0, mode="recover", **kw):
    BEEPS.clear()
    f = FakeCam(**kw); c = R.Cam("SIM", opener=f); R.LOG = R.Log(os.devnull)
    real, sys.stdout = sys.stdout, io.StringIO()
    try: rc = R.recover(c, KIT, list(nets), lambda q: ans, limit) if mode == "recover" else R.check(c, KIT)
    except R.Stop as e: rc = f"STOP {e}"
    finally: text, sys.stdout = sys.stdout.getvalue(), real
    return f, rc, text


FAILED = []
def t(name, cond, extra=""):
    print(("PASS  " if cond else "FAIL  ") + name, extra, flush=True)
    if not cond: FAILED.append(name)


if __name__ == "__main__":
    random.seed(7)
    ok = lambda f: bytes(f.flash) == IMG
    f, rc, o = go();                     t("normal run", rc == 0 and ok(f) and f.writes == [20000000] and BEEPS == ["good", "tick", "good"], BEEPS)
    t("payload never uses saveenv, sf erase or sf write", not re.search(r"saveenv|sf erase|sf write", " ".join(R.payload("x", 1))))
    t("nothing is sent after 'run rc_go'", f.sent_after_arm == b"")
    f, rc, o = go(ans="no");             t("cancelled: nothing sent, nothing written", rc == 0 and f.sent == 0 and not f.writes)
    f, rc, o = go(noise=0.004);          t("noisy contact", rc == 0 and ok(f), f"({o.count('echo differs')} garbled lines rejected)")
    f, rc, o = go(drop_after=5);         t("USB adapter drops while typing", rc == 0 and ok(f) and f.opens >= 2)
    f, rc, o = go(linux=True);           t("camera was running Linux, then power-cycled", rc == 0 and ok(f))
    f, rc, o = go(cut_after="RC-SD-OK"); t("wires removed at the beep, camera finishes alone", ok(f) and f.state == "booted" and f.sent_after_arm == b"" and BEEPS[0] == "good")
    f, rc, o = go(cut_after="bytes read"); t("wires lost before the beep: user is told it is unsure", rc == 1 and BEEPS[0] == "bad" or ok(f) and BEEPS[0] == "bad")
    f, rc, o = go(bad_hz=[20000000]);    t("bad write at 20 MHz is repeated at 12 MHz", rc == 0 and ok(f) and f.writes == [20000000, 12000000])
    f, rc, o = go(bad_hz=[20000000, 12000000, 6000000]); t("flash never verifies: reported, camera NOT rebooted", rc == 1 and f.state == "uboot" and "FAILED" in o)
    f, rc, o = go(card=IMG[:-1] + b"X"); t("corrupt image on SD: nothing written", "STOP" in str(rc) and not f.writes)
    f, rc, o = go(card=None);            t("no SD card: nothing written", "STOP" in str(rc) and not f.writes)
    f, rc, o = go(layout=False);         t("other camera / layout: nothing written", "STOP" in str(rc) and not f.writes)
    f, rc, o = go(mode="check");         t("--check writes nothing", rc == 0 and not f.writes and "UNKNOWN" in o)
    seen = iter([{"10.0.0.5"}, {"10.0.0.5", "10.0.0.9"}]); R.find_cams = lambda n: next(seen)
    real_time = time.time; t0 = real_time(); R.time.time = lambda: t0 + (real_time() - t0) * 40
    f, rc, o = go(nets=["x"], limit=60, cut_after="RC-SD-OK"); R.time.time = real_time
    t("wires off: success detected over the network", rc == 0 and "http://10.0.0.9:81" in o and "10.0.0.5:81" not in o)
    class BadDisk:
        def write(s, d): raise OSError("network drive is gone")
        flush = write
    L = R.Log(os.devnull); L.f = BadDisk(); R.Log, keep = (lambda p: L), R.Log
    f, rc, o = go(); R.Log = keep;       t("log drive disappears: recovery is not disturbed", rc == 0 and ok(f) and f.opens == 1)
    h = P.make_conf("b301368"); typ, k, r, u = struct.unpack_from("<4I", h, 8)
    t("SD-only header: 80 bytes, only usr.sqsh4 selected", len(h) == 80 and h[:6] == b"HT_FW\0" and (typ % 10, typ // 10 % 10, typ // 100 % 10) == (0, 0, 1) and u == R.APP_LEN)
    with tempfile.TemporaryDirectory() as d:
        P.check_drive = lambda r: None; P.getpass.getpass = lambda q: "test pass"; real, sys.stdout = sys.stdout, io.StringIO()
        sys.argv = ["p", d, "--sd-only", "--wifi", "Net"]; P.main(); one = sorted(os.listdir(d)); v = open(os.path.join(d, P.CONF), "rb").read()[0x40:].rstrip(b"\0")
        sys.argv = ["p", d]; P.main(); two = sorted(os.listdir(d)); sys.stdout = real
        t("prepare_sd: SD-only card", one == ["cam.conf", P.CONF, P.IMAGE] and len(v) == 15, v)
        t("prepare_sd: UART card disables self-flashing", P.CONF not in two and P.IMAGE in two)
    print(f"\n{'ALL PASSED' if not FAILED else 'FAILED: ' + ', '.join(FAILED)}")
    sys.exit(bool(FAILED))
