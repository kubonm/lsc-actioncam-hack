#!/usr/bin/env python3
"""Make the files for a GitHub release:

    python firmware/package.py <mtd7 image> <kit folder> <commit hash>

(build/release.sh makes both.) Writes out/release-<hash>/: the image for the WebUI update, the
SD card for a new camera (our part only, the camera adds its own original firmware), the card
and the UART kit for a dead camera and SHA256SUMS.txt. Only files tracked by git and
the files named here get into the archives, so local logs, backups and settings cannot leak.
"""
import hashlib, json, os, re, shutil, subprocess, sys, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "sd", "recovery"))
sys.dont_write_bytecode = True
import prepare_sd as P


def tracked(folder, ver):
    """{path inside the folder: bytes} as committed in <ver>, not as they lie on this disk."""
    git = lambda *a: subprocess.run(["git", "-C", ROOT, *a], capture_output=True, check=True).stdout
    names = git("ls-tree", "-r", "--name-only", ver, folder + "/").decode().splitlines()
    out = {}
    for n in names:
        if n.endswith(".gitkeep"):
            continue
        data = git("show", f"{ver}:{n}")
        if n.endswith(".bat"):
            data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
        out[n[len(folder) + 1:]] = data
    return out


def make_zip(path, files):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name in sorted(files):
            info = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, files[name])
    with zipfile.ZipFile(path) as z:
        if z.testzip() or {n: z.read(n) for n in z.namelist()} != files:
            sys.exit(f"ERROR: {path} does not contain what was packed")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    image, kitdir, ver = sys.argv[1:]
    if not re.fullmatch(r"[0-9a-f]{7}", ver):
        sys.exit("ERROR: the version must be the 7-character commit hash")
    img = P.read_image(image)
    ours = {}
    for d, _, files in os.walk(kitdir):
        for n in files:
            p = os.path.join(d, n)
            with open(p, "rb") as f:
                ours["kit/" + os.path.relpath(p, kitdir).replace(os.sep, "/")] = f.read()
    if ours.get("kit/usr/local/fw_version", b"").decode().strip() != ver:
        sys.exit("ERROR: the kit is for another version")
    if P.kit_info(img, ver)["md5"] not in ours["kit/expected.txt"].decode():
        sys.exit("ERROR: the image is not one of those in kit/expected.txt")
    for need in ("kit/tools/mksquashfs", "kit/tools/unsquashfs", "kit/uapply", "kit/assemble.sh", "kit/pack.sh", "kit/usr/local/mtd_update"):
        if need not in ours:
            sys.exit(f"ERROR: {need} is missing")
    if any(b"anyka_ipc" in os.path.basename(n).encode() and not n.startswith("kit/patches/") for n in ours):
        sys.exit("ERROR: vendor software in the kit")

    out = os.path.join(ROOT, "out", f"release-{ver}")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    with open(os.path.join(out, f"mtd7_{ver}.bin"), "wb") as f:
        f.write(img)

    card = tracked("sd/new", ver)
    card.update(ours)
    make_zip(os.path.join(out, f"new-camera-sd-card_{ver}.zip"), card)

    kit = tracked("sd/recovery", ver)
    kit["card/" + P.IMAGE] = img
    kit["sd-only/" + P.CONF] = P.make_conf(ver)
    kit["kit.json"] = (json.dumps(P.kit_info(img, ver), indent=2) + "\n").encode()
    make_zip(os.path.join(out, f"recovery-kit_{ver}.zip"), {f"lsc-recovery/{k}": v for k, v in kit.items()})

    md5 = P.kit_info(img, ver)["md5"]
    dead = {P.IMAGE: img, P.CONF: P.make_conf(ver), "second-try/" + P.CONF: P.make_conf(ver + "-b"),
            "MD5.txt": f"{md5}  /dev/mtd7 after a successful recovery, version {ver}\r\n".encode(),
            "README.md": kit["README.md"]}
    make_zip(os.path.join(out, f"dead-camera-sd-card_{ver}.zip"), {k: v for k, v in dead.items()})

    sums = ""
    for n in sorted(os.listdir(out)):
        with open(os.path.join(out, n), "rb") as f:
            sums += f"{hashlib.sha256(f.read()).hexdigest()}  {n}\n"
    with open(os.path.join(out, "SHA256SUMS.txt"), "w", newline="\n") as f:
        f.write(sums)
    print(sums + f"-> out/release-{ver}")


if __name__ == "__main__":
    main()
