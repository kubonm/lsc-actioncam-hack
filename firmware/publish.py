#!/usr/bin/env python3
"""Publish a firmware image: python firmware/publish.py <image.bin> <commit hash>

Afterwards firmware/ holds exactly one image, the newest one (mtd7_<hash>.bin), LATEST.txt
describes it, previous images are in firmware/older/, the recovery kit is rebuilt and sd/new/ gets the
kit of this release (out/kit from build/release.sh), so sd/new/ is the ready new-camera card.
Run it after the image has been flashed and checked on the cameras.
"""
import glob, hashlib, os, re, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SIZE = 5242880


def md5(path):
    with open(path, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, ver = sys.argv[1:]
    if not re.fullmatch(r"[0-9a-f]{7}", ver):
        sys.exit("ERROR: the version must be the 7-character commit hash")
    r = subprocess.run(["git", "-C", ROOT, "log", "-1", "--format=%s", ver + "^{commit}"],
                       capture_output=True, text=True, encoding="utf-8")
    if r.returncode:
        sys.exit(f"ERROR: {ver} is not a commit in this repository")
    with open(src, "rb") as f:
        head = f.read(4)
    if os.path.getsize(src) != SIZE or head != b"hsqs":
        sys.exit("ERROR: not an mtd7 image (5242880 bytes, squashfs)")

    name = f"mtd7_{ver}.bin"
    dst = os.path.join(HERE, name)
    if os.path.abspath(src) != dst:
        shutil.copy2(src, dst + ".tmp")
        if md5(src) != md5(dst + ".tmp"):
            sys.exit("ERROR: the copy differs from the source")
        os.replace(dst + ".tmp", dst)
    older = os.path.join(HERE, "older")
    os.makedirs(older, exist_ok=True)
    for p in glob.glob(os.path.join(HERE, "*.bin")):
        if os.path.basename(p) != name:
            os.replace(p, os.path.join(older, os.path.basename(p)))
    with open(os.path.join(HERE, "LATEST.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(f"file:      {name}\nversion:   {ver}\nmd5:       {md5(dst)}\n"
                f"published: {time.strftime('%Y-%m-%d %H:%M')}\nchange:    {r.stdout.strip()}\n")
    subprocess.run([sys.executable, os.path.join(ROOT, "sd", "recovery", "prepare_sd.py"),
                    "--build", dst, "--version", ver], check=True)
    # sd/new/ = the new-camera card: our part (kit/) must belong to exactly this image
    kit, card_kit = os.path.join(ROOT, "out", "kit"), os.path.join(ROOT, "sd", "new", "kit")
    exp = os.path.join(kit, "expected.txt")
    if os.path.isfile(exp) and md5(dst) in open(exp, encoding="utf-8").read():
        if os.path.isdir(card_kit):
            shutil.rmtree(card_kit)
        shutil.copytree(kit, card_kit)
        print("sd/new/kit = kit of " + ver)
        # and the ready image: the card then writes it at once instead of building it on the camera
        # (several minutes). Ignored by git, so the public card still builds from the camera's own firmware.
        shutil.copy2(dst, os.path.join(ROOT, "sd", "new", "mtd7_final.bin"))
        print("sd/new/mtd7_final.bin = " + name)
    else:
        print("WARNING: out/kit does not belong to this image, sd/new/kit left as it was")
    print(f"Published firmware/{name}")


if __name__ == "__main__":
    main()
