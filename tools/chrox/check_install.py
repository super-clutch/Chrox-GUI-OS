#!/usr/bin/env python3
# Chrox 1.0: checks a disk image after the installer ran (QEMU tests).
#   check_install.py dual  before.img after.img build-dir   (dual boot: nothing existing may change)
#   check_install.py clean after.img build-dir               (whole disk)
# Uses sgdisk, fsck.fat and mtools from the host.
import hashlib
import os
import subprocess
import sys
import tempfile

ESP = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
SYS = "897E827A-6F25-4C78-9FDF-DE51E05D3A64"
DATA = "C7DEF388-FDCA-49F9-AE3F-FDFEF67D1B98"
FAILS = []


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def check(ok, what):
    print(("  ok    " if ok else "  FAIL  ") + what)
    if not ok:
        FAILS.append(what)


def parts(img):
    out = run(["sgdisk", "-p", img]).stdout.splitlines()
    res = []
    for line in out:
        f = line.split()
        if len(f) >= 6 and f[0].isdigit():
            num = int(f[0])
            info = run(["sgdisk", "-i", str(num), img]).stdout
            typ = uniq = name = ""
            for il in info.splitlines():
                if il.startswith("Partition GUID code:"):
                    typ = il.split(":")[1].split()[0]
                elif il.startswith("Partition unique GUID:"):
                    uniq = il.split(":")[1].strip()
                elif il.startswith("Partition name:"):
                    name = il.split(":", 1)[1].strip().strip("'")
            res.append({"num": num, "first": int(f[1]), "last": int(f[2]), "type": typ, "guid": uniq, "name": name})
    return res


def region_hash(img, first, last):
    h = hashlib.sha256()
    with open(img, "rb") as f:
        f.seek(first * 512)
        left = (last - first + 1) * 512
        while left:
            b = f.read(min(left, 1 << 22))
            if not b:
                break
            h.update(b)
            left -= len(b)
    return h.hexdigest()


def extract(img, p, path):
    with open(img, "rb") as f, open(path, "wb") as o:
        f.seek(p["first"] * 512)
        left = (p["last"] - p["first"] + 1) * 512
        while left:
            b = f.read(min(left, 1 << 22))
            o.write(b)
            left -= len(b)


def mread(fsimg, path):
    r = subprocess.run(["mtype", "-i", fsimg, "::" + path], capture_output=True, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
    return r.stdout if r.returncode == 0 else None


def sha(b):
    return hashlib.sha256(b).hexdigest() if b is not None else None


def check_system(after, sysp, build, tmp):
    simg = os.path.join(tmp, "sys.img")
    extract(after, sysp, simg)
    r = run(["fsck.fat", "-n", simg])
    check(r.returncode == 0, "the Chrox system partition passes fsck.fat (%s)" % (r.stdout.strip().splitlines() or [""])[-1])
    elf = open(os.path.join(build, "chrox.elf"), "rb").read()
    check(mread(simg, "/boot/chrox.elf") == elf, "/boot/chrox.elf equals the built kernel (%d bytes)" % len(elf))
    font = os.path.join(os.path.dirname(build), "cache", "font.chxf")
    if os.path.isfile(font):
        check(mread(simg, "/assets/font.chxf") == open(font, "rb").read(), "/assets/font.chxf equals the built font atlas")
    check(mread(simg, "/assets/skk-starter.txt") is not None, "/assets/skk-starter.txt present")
    check(mread(simg, "/boot/BOOTX64.EFI") is not None, "/boot/BOOTX64.EFI (Limine, for later reinstalls) present")


def main():
    mode = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="chrox-check-")
    if mode == "dual":
        before, after, build = sys.argv[2], sys.argv[3], sys.argv[4]
        r = run(["sgdisk", "-v", after])
        check("No problems found" in r.stdout, "sgdisk -v: GPT (primary and backup) consistent")
        old, new = parts(before), parts(after)
        for p in old:
            q = next((x for x in new if x["num"] == p["num"]), None)
            check(q is not None and all(q[k] == p[k] for k in ("first", "last", "type", "guid", "name")),
                  "partition %d (%s) unchanged in the GPT" % (p["num"], p["name"]))
        for p in old:
            if p["type"] != ESP:
                check(region_hash(before, p["first"], p["last"]) == region_hash(after, p["first"], p["last"]),
                      "partition %d (%s): every byte unchanged" % (p["num"], p["name"]))
        added = [x for x in new if x["num"] not in [p["num"] for p in old]]
        sysp = next((x for x in added if x["type"] == SYS), None)
        datp = next((x for x in added if x["type"] == DATA), None)
        check(sysp is not None and datp is not None, "two partitions added: Chrox system and Chrox data")
        last_old = max(p["last"] for p in old)
        check(all(x["first"] > last_old for x in added), "the new partitions are only in space that was unallocated")
        # the ESP: the old files are unchanged, \EFI\chrox has been added, fsck is clean
        esp_old = next(p for p in old if p["type"] == ESP)
        e0, e1 = os.path.join(tmp, "esp0.img"), os.path.join(tmp, "esp1.img")
        extract(before, esp_old, e0)
        extract(after, esp_old, e1)
        r = run(["fsck.fat", "-n", e1])
        check(r.returncode == 0, "the ESP passes fsck.fat after the install")
        for f in ("/EFI/Microsoft/Boot/bootmgfw.efi", "/EFI/Microsoft/Boot/BCD", "/EFI/BOOT/BOOTX64.EFI", "/EFI/ubuntu/shimx64.efi"):
            check(sha(mread(e0, f)) == sha(mread(e1, f)) and mread(e1, f) is not None, "ESP file %s unchanged" % f)
        lim = open("/home/claude/ext/limine-bin/BOOTX64.EFI", "rb").read()
        check(mread(e1, "/EFI/chrox/BOOTX64.EFI") == lim, "\\EFI\\chrox\\BOOTX64.EFI is Limine")
        conf = mread(e1, "/EFI/chrox/limine.conf")
        check(conf is not None and sysp is not None and sysp["guid"].lower().encode() in conf,
              "\\EFI\\chrox\\limine.conf points at the Chrox system partition")
        if conf:
            check(b"bootmgfw.efi" in conf and b"shimx64.efi" in conf, "the boot menu also offers Windows and Linux (ubuntu)")
            print("---- limine.conf ----\n" + conf.decode("utf-8", "replace") + "---------------------")
        if sysp:
            check_system(after, sysp, build, tmp)
    else:
        after, build = sys.argv[2], sys.argv[3]
        r = run(["sgdisk", "-v", after])
        check("No problems found" in r.stdout, "sgdisk -v: GPT (primary and backup) consistent")
        new = parts(after)
        esp = next((x for x in new if x["type"] == ESP), None)
        sysp = next((x for x in new if x["type"] == SYS), None)
        datp = next((x for x in new if x["type"] == DATA), None)
        check(len(new) == 3 and esp and sysp and datp, "new GPT: ESP, Chrox system, Chrox data")
        if esp:
            e1 = os.path.join(tmp, "esp.img")
            extract(after, esp, e1)
            r = run(["fsck.fat", "-n", e1])
            check(r.returncode == 0, "the new ESP passes fsck.fat")
            lim = open("/home/claude/ext/limine-bin/BOOTX64.EFI", "rb").read()
            check(mread(e1, "/EFI/BOOT/BOOTX64.EFI") == lim, "\\EFI\\BOOT\\BOOTX64.EFI is Limine")
            conf = mread(e1, "/EFI/BOOT/limine.conf")
            check(conf is not None and sysp is not None and sysp["guid"].lower().encode() in conf, "limine.conf points at the system partition")
        if sysp:
            check_system(after, sysp, build, tmp)
    print("RESULT: %s" % ("OK" if not FAILS else "%d failure(s)" % len(FAILS)))
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
