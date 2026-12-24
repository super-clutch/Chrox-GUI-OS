#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Chrox 1.0 ISO builder (tools/build_iso.py)

Builds the Chrox kernel (a Fascon 1.0 program) for x86_64 PCs, links it with the BSP bsp/pc-x86_64-limine, and makes a
hybrid ISO that boots through Limine (BSD-2-Clause) on UEFI (x86_64) and on legacy BIOS machines.

  python3 tools/build_iso.py --profile oss-public     ->  build/chrox-oss.iso
  python3 tools/build_iso.py --profile personal       ->  build/chrox-personal.iso

Profiles (see docs/CHROX-1.0.ja.md):
  oss-public  redistributable: only MIT / BSD / Apache-2.0 / CC0 / OFL material in the image. Fonts, dictionaries and
              certificates are fetched at build time from their official URLs and checked against pinned SHA-256 values
              (tools/chrox/assets.json); vendor firmware is never put into the image (chrox-fetch-firmware explains how
              to get it after installation)
  personal    everything of oss-public, plus whatever you put into a local folder (--personal-dir, default
              ~/.chrox/personal): firmware, larger dictionaries, codecs you are licensed to use. Not for redistribution

Nothing here runs third-party code on the build machine: Limine files are copied into the ISO as data. `limine
bios-install` (needed only to boot the ISO from a USB stick on a legacy BIOS PC) is run only when you pass a limine
host tool you built or downloaded yourself (--limine-tool).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BSP = os.path.join(ROOT, "bsp", "pc-x86_64-limine")
VERSION = "1.0"

CFLAGS = [
    "-O2", "-std=c11", "-ffreestanding", "-fno-builtin", "-nostdlib", "-mno-red-zone", "-fno-pic", "-fno-pie",
    "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-mcmodel=small", "-Wall", "-Wextra",
    "-fno-omit-frame-pointer",  # the panic screen prints the call chain
    "-DFASCON2_FREESTANDING", "-DFASCON2_HEAP_SIZE=64", "-DFASCON2_FRAME_SIZE=64",
]


def log(msg):
    print("[build_iso] " + msg, flush=True)


def die(msg):
    print("[build_iso] error: " + msg, file=sys.stderr, flush=True)
    sys.exit(1)


def which(names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


def run(cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode != 0:
        die("command failed: %s\n%s" % (" ".join(cmd), r.stdout[-6000:]))
    return r.stdout


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def find_fascon(arg):
    for c in ([arg] if arg else []) + [os.path.join(ROOT, "target", "release", "fascon"), shutil.which("fascon")]:
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    die("the Fascon 1.0 compiler was not found: run `cargo build --release` or pass --fascon")


def is_smp_c(c_text):
    return re.search(r"^#define FASCON2_SMP 1", c_text, re.M) is not None


def profile_defs(c_text):
    out = []
    for name in ("FASCON2_RTOS", "FASCON2_GENERIC_OS", "FASCON2_GC", "FASCON2_HPC", "FASCON2_ID64"):
        if re.search(r"^#define %s 1" % name, c_text, re.M):
            out.append("-D%s=1" % name)
    return out


def join_kernel(folder, work):
    """the kernel is a folder of .fsc files: join them into one compilation unit (Fascon resolves names in two passes, so
    the order does not matter; files are joined by name, 00_main.fsc first). Diagnostics point into the joined file, whose
    `// ==== file: x.fsc ====` lines tell where each part came from"""
    parts = []
    names = sorted(n for n in os.listdir(folder) if n.endswith(".fsc"))
    for n in names:
        text = open(os.path.join(folder, n), encoding="utf-8").read()
        if "'" in text:
            die("%s contains a single quote (Fascon 1.0 rejects it even in comments: F0001)" % n)
        parts.append("// ==== file: %s ====" % n)
        parts.append(text)
    out = os.path.join(work, "chrox.fsc")
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(parts))
    log("kernel sources: %d files, %d lines -> %s" % (len(names), sum(p.count("\n") + 1 for p in parts[1::2]), os.path.relpath(out, ROOT)))
    return out


def build_kernel(args, work):
    fascon = find_fascon(args.fascon)
    clang = which(["clang", "clang-18", "clang-17", "clang-19", "clang-20"])
    lld = which(["ld.lld", "ld.lld-18", "ld.lld-17", "ld.lld-19", "ld.lld-20"])
    if not clang or not lld:
        die("clang and ld.lld (LLVM) are needed: apt install clang lld / winget install LLVM.LLVM / brew install llvm lld")
    cdir = os.path.join(work, "c")
    os.makedirs(cdir, exist_ok=True)
    kernel = os.path.abspath(args.kernel)
    if os.path.isdir(kernel):
        kernel = join_kernel(kernel, work)
    log("fascon build %s --target x86_64" % os.path.relpath(kernel, ROOT))
    run([fascon, "build", kernel, "--target", "x86_64", "--out-dir", cdir, "--lang", "en"])
    name = os.path.splitext(os.path.basename(kernel))[0]
    c_file = os.path.join(cdir, name + ".fascon.c")
    c_text = open(c_file, encoding="utf-8").read()
    flags = list(CFLAGS) + ["-march=" + args.march, "-DFASCON2_MAX_CPUS=%du" % args.cores] + (["-g"] if args.debug else []) + os.environ.get("CHROX_EXTRA_CFLAGS", "").split()
    if is_smp_c(c_text):
        flags += ["-DFASCON2_SMP=1", "-ftls-model=local-exec"]
    flags += profile_defs(c_text)
    flags += ["-DCHROX_PROFILE_%s=1" % args.profile.upper().replace("-", "_")]
    inc = ["-I" + cdir, "-I" + BSP]
    objs = []
    for src, obj in [(os.path.join(BSP, "boot.S"), "boot.o"), (os.path.join(BSP, "bsp.c"), "bsp.o"),
                     (os.path.join(BSP, "chrox_services.c"), "services.o"), (c_file, "kernel.o")]:
        o = os.path.join(work, obj)
        run([clang, "--target=x86_64-none-elf"] + flags + inc + ["-c", src, "-o", o])
        objs.append(o)
    ld_in = open(os.path.join(BSP, "kernel.ld.in"), encoding="utf-8").read()
    ld = os.path.join(work, "kernel.ld")
    with open(ld, "w", encoding="utf-8") as f:
        f.write(ld_in.replace("@NCPU@", str(args.cores)).replace("@BASE@", "0x1000000"))
    elf = os.path.join(work, "chrox.elf")
    run([lld, "-T", ld, "-nostdlib", "-static", "-z", "max-page-size=4096", "--no-relax"] + objs + ["-o", elf])
    log("kernel: %s (%d KiB on disk, SMP %s, up to %d cores)" % (os.path.relpath(elf, ROOT), os.path.getsize(elf) // 1024,
                                                              "yes" if is_smp_c(c_text) else "no", args.cores))
    return elf


def find_limine(args):
    d = args.limine_dir or os.environ.get("CHROX_LIMINE_DIR")
    if not d:
        d = os.path.join(ROOT, "build", "cache", "limine-%s-binary" % args.limine_version)
        if not os.path.isdir(d):
            git = which(["git"])
            if not git or args.offline:
                die("Limine %s binaries are needed: pass --limine-dir (a checkout of the v%s-binary tag)" % (args.limine_version, args.limine_version))
            log("fetching Limine v%s-binary (BSD-2-Clause) from github.com/limine-bootloader/limine" % args.limine_version)
            run([git, "clone", "-q", "--depth", "1", "--branch", "v%s-binary" % args.limine_version,
                 "https://github.com/limine-bootloader/limine.git", d])
    need = ["limine-bios.sys", "limine-bios-cd.bin", "limine-uefi-cd.bin", "BOOTX64.EFI", "LICENSE"]
    for n in need:
        if not os.path.isfile(os.path.join(d, n)):
            die("%s is missing in %s" % (n, d))
    pins = load_json(os.path.join(ROOT, "tools", "chrox", "limine-pins.json"))
    pin = pins.get(args.limine_version, {})
    for n in need:
        got = sha256(os.path.join(d, n))
        if n in pin and pin[n] != got:
            die("Limine file %s does not match the pinned SHA-256 (%s != %s)" % (n, got, pin[n]))
    return d


def load_json(p):
    try:
        with open(p, encoding="utf-8") as f:
            return json.load(f)
    except FileNotFoundError:
        return {}


def read_deb_member(deb, member):
    """one file out of a .deb (ar archive with data.tar.xz / .gz / .zst), with the Python standard library (zstd: the
    zstd program or the zstandard module when present)"""
    import io
    import tarfile
    data = open(deb, "rb").read()
    if data[:8] != b"!<arch>\n":
        die("%s is not a .deb archive" % deb)
    off, parts = 8, {}
    while off + 60 <= len(data):
        hdr = data[off:off + 60]
        name = hdr[:16].decode("ascii", "replace").strip().rstrip("/")
        size = int(hdr[48:58].decode("ascii").strip())
        parts[name] = data[off + 60:off + 60 + size]
        off += 60 + size + (size & 1)
    for name, blob in parts.items():
        if not name.startswith("data.tar"):
            continue
        if name.endswith(".zst"):
            zstd = which(["zstd", "unzstd"])
            if zstd:
                blob = subprocess.run([zstd, "-dc"], input=blob, stdout=subprocess.PIPE, check=True).stdout
            else:
                try:
                    import zstandard  # type: ignore
                    blob = zstandard.ZstdDecompressor().decompressobj().decompress(blob)
                except ImportError:
                    die("%s is zstd-compressed: install zstd (apt install zstd / winget install zstd) or pass --font" % deb)
            mode = "r:"
        else:
            mode = "r:*"
        with tarfile.open(fileobj=io.BytesIO(blob), mode=mode) as t:
            for m in t.getmembers():
                if m.name == member or m.name.lstrip("./") == member.lstrip("./"):
                    return t.extractfile(m).read()
    die("%s: %s not found" % (deb, member))


def download(url, dest):
    if not os.path.isfile(dest):
        log("downloading %s" % url)
        urllib.request.urlretrieve(url, dest + ".part")
        os.replace(dest + ".part", dest)
    return dest


def resolve_font(a, args, cache):
    """the source font of the glyph atlas: --font, a system copy of the same package, or the pinned .deb"""
    if args.font:
        return args.font, None
    for p in a.get("local", []):
        if os.path.isfile(p):
            got = sha256(p)
            if got != a.get("member_sha256"):
                log("note: %s differs from the pinned version (%s); using it anyway (a local file you installed)" % (p, got[:12]))
            lic = "/usr/share/doc/fonts-noto-cjk/copyright"
            return p, (open(lic, encoding="utf-8", errors="replace").read() if os.path.isfile(lic) else None)
    if args.offline:
        return None, None
    deb = os.path.join(cache, os.path.basename(a["deb_url"]))
    try:
        download(a["deb_url"], deb)
    except Exception as e:  # noqa: BLE001
        log("could not download %s: %s" % (a["deb_url"], e))
        return None, None
    if sha256(deb) != a["deb_sha256"]:
        os.remove(deb)
        die("%s: SHA-256 mismatch (the download was removed)" % deb)
    font = os.path.join(cache, "NotoSansCJK-Regular.ttc")
    if not os.path.isfile(font):
        blob = read_deb_member(deb, a["deb_member"])
        if hashlib.sha256(blob).hexdigest() != a["member_sha256"]:
            die("the font inside %s does not match the pinned SHA-256" % deb)
        with open(font, "wb") as f:
            f.write(blob)
    lic = read_deb_member(deb, a["deb_license_member"]).decode("utf-8", "replace")
    return font, lic


def ofl_text(copyright_text):
    """the SIL OFL 1.1 section of a Debian copyright file"""
    if not copyright_text:
        return None
    i = copyright_text.find("SIL OPEN FONT LICENSE Version 1.1")
    if i < 0:
        return copyright_text
    body = copyright_text[i:]
    lines = [ln[1:] if ln.startswith(" ") else ln for ln in body.splitlines()]
    return "Noto Sans CJK / Noto Sans Mono CJK: Copyright 2014-2021 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'.\n" \
           "Packaged by Google as Noto CJK. Converted to a bitmap atlas (font.chxf) by tools/chrox/mkfont_cjk.py.\n\n" + \
           "\n".join(".".join(ln) if ln == "." else ln for ln in lines) + "\n"


def fetch_assets(args, iso):
    """oss-public assets: official sources + pinned SHA-256; personal: also the local folder"""
    spec = load_json(os.path.join(ROOT, "tools", "chrox", "assets.json"))
    adir = os.path.join(iso, "assets")
    os.makedirs(adir, exist_ok=True)
    cache = os.path.join(ROOT, "build", "cache", "assets")
    os.makedirs(cache, exist_ok=True)
    modules = []
    manifest = []
    for a in spec.get("assets", []):
        if args.profile not in a.get("profiles", ["oss-public", "personal"]):
            continue
        out = os.path.join(adir, a["file"])
        kind = a.get("kind")
        ok = False
        if kind == "font":
            cached = os.path.join(cache, a["file"])
            src, lic = resolve_font(a, args, cache)
            if src:
                key = sha256(src)[:16]
                stamp = cached + "." + key
                if not os.path.isfile(stamp):
                    log("converting %s into the glyph atlas" % src)
                    run([sys.executable, "-I", os.path.join(ROOT, "tools", "chrox", a["convert"]), src, cached])
                    open(stamp, "w").close()
                shutil.copyfile(cached, out)
                text = ofl_text(lic)
                if text:
                    with open(os.path.join(iso, "LICENSES", a["license_file"]), "w", encoding="utf-8") as f:
                        f.write(text)
                ok = True
        elif kind == "repo":
            shutil.copyfile(os.path.join(ROOT, a["path"]), out)
            ok = True
        elif kind == "url":
            cached = os.path.join(cache, a["file"])
            if not os.path.isfile(cached) and not args.offline:
                try:
                    download(a["url"], cached)
                    want = None
                    if a.get("sha256_url"):
                        tmp = cached + ".sha256"
                        download(a["sha256_url"], tmp)
                        want = open(tmp, encoding="utf-8").read().split()[0]
                    if want and sha256(cached) != want:
                        os.remove(cached)
                        die("%s: SHA-256 mismatch" % a["file"])
                except SystemExit:
                    raise
                except Exception as e:  # noqa: BLE001 — optional asset
                    log("could not fetch %s: %s (built without it)" % (a["file"], e))
            if os.path.isfile(cached):
                shutil.copyfile(cached, out)
                ok = True
        if not ok:
            if a.get("required"):
                die("required asset %s is missing" % a["file"])
            log("asset %s: not available, skipped (the kernel shows it as missing)" % a["file"])
            continue
        modules.append((a["module"], "/assets/" + a["file"]))
        manifest.append("%s  %s  (%s)" % (sha256(out), a["file"], a.get("license", "?")))
        log("asset %s -> module %s (%s, %d bytes)" % (a["file"], a["module"], a.get("license", "?"), os.path.getsize(out)))
    if args.profile == "personal":
        pdir = os.path.expanduser(args.personal_dir)
        if os.path.isdir(pdir):
            for n in sorted(os.listdir(pdir)):
                p = os.path.join(pdir, n)
                if os.path.isfile(p):
                    shutil.copyfile(p, os.path.join(adir, n))
                    manifest.append("%s  %s  (personal, not for redistribution)" % (sha256(p), n))
                    log("personal file %s copied (not for redistribution)" % n)
        else:
            log("personal folder %s does not exist: the personal image has the same contents as oss-public" % pdir)
    with open(os.path.join(adir, "MANIFEST.sha256"), "w", encoding="utf-8") as f:
        f.write("\n".join(manifest) + "\n")
    return modules


def limine_conf(args, modules):
    res = args.resolution + "x32"
    lines = [
        "# Chrox %s boot menu (Limine). Generated by tools/build_iso.py" % VERSION,
        "timeout: %d" % args.timeout,
        "serial: yes",
        "interface_branding: Chrox %s" % VERSION,
        "interface_branding_colour: 6",
        "",
    ]

    def entry(title, cmdline, comment):
        e = ["/" + title, "    comment: " + comment, "    protocol: multiboot2", "    path: boot():/boot/chrox.elf",
             "    cmdline: " + cmdline, "    resolution: " + res]
        for mod, path in modules:
            e += ["    module_path: boot():" + path, "    module_string: " + mod]
        return e + [""]
    base = ("chrox.profile=%s %s" % (args.profile, args.cmdline)).strip()
    lines += entry("Chrox %s" % VERSION, base, "Start Chrox (desktop)")
    lines += entry("Chrox %s (installer)" % VERSION, base + " chrox.installer=1", "Install Chrox: dual boot next to Windows / Linux, or the whole disk")
    lines += entry("Chrox %s (safe mode: one core, no networking)" % VERSION, base + " chrox.safe=1 chrox.cores=1", "Start with one core only")
    return "\n".join(lines) + "\n"


def make_iso(args, elf, work):
    xorriso = which(["xorriso"])
    if not xorriso:
        die("xorriso is needed: apt install xorriso / brew install xorriso / MSYS2: pacman -S xorriso")
    limine = find_limine(args)
    iso = os.path.join(work, "iso")
    if os.path.isdir(iso):
        shutil.rmtree(iso)
    for d in ("boot/limine", "EFI/BOOT", "assets", "LICENSES"):
        os.makedirs(os.path.join(iso, d), exist_ok=True)
    shutil.copyfile(elf, os.path.join(iso, "boot", "chrox.elf"))
    for n in ("limine-bios.sys", "limine-bios-cd.bin", "limine-uefi-cd.bin"):
        shutil.copyfile(os.path.join(limine, n), os.path.join(iso, "boot", "limine", n))
    shutil.copyfile(os.path.join(limine, "BOOTX64.EFI"), os.path.join(iso, "EFI", "BOOT", "BOOTX64.EFI"))
    if os.path.isfile(os.path.join(limine, "BOOTIA32.EFI")):
        shutil.copyfile(os.path.join(limine, "BOOTIA32.EFI"), os.path.join(iso, "EFI", "BOOT", "BOOTIA32.EFI"))
    shutil.copyfile(os.path.join(limine, "LICENSE"), os.path.join(iso, "LICENSES", "LIMINE-BSD-2-Clause.txt"))
    for n in ("LICENSE-APACHE", "LICENSE-MIT", "SECURITY.md", "DCO.md", "THIRD_PARTY_NOTICES.md"):
        p = os.path.join(ROOT, n)
        if os.path.isfile(p):
            shutil.copyfile(p, os.path.join(iso, "LICENSES", n))
    modules = fetch_assets(args, iso)
    # every license text in one file: the installer copies it next to the installed binaries
    lic_dir = os.path.join(iso, "LICENSES")
    with open(os.path.join(lic_dir, "ALL-LICENSES.txt"), "w", encoding="utf-8") as out:
        out.write("Chrox %s: license texts of everything on this medium (see THIRD_PARTY_NOTICES.md)\n" % VERSION)
        for n in sorted(os.listdir(lic_dir)):
            if n == "ALL-LICENSES.txt":
                continue
            out.write("\n" + "=" * 78 + "\n" + n + "\n" + "=" * 78 + "\n\n")
            with open(os.path.join(lic_dir, n), encoding="utf-8", errors="replace") as f:
                out.write(f.read())
    # the installer copies these from memory to the disk: the kernel itself, the Limine UEFI program and the licenses
    modules += [("kernel", "/boot/chrox.elf"), ("efi", "/EFI/BOOT/BOOTX64.EFI"), ("licenses", "/LICENSES/ALL-LICENSES.txt")]
    with open(os.path.join(iso, "boot", "limine", "limine.conf"), "w", encoding="utf-8") as f:
        f.write(limine_conf(args, modules))
    with open(os.path.join(iso, "CHROX-VERSION.txt"), "w", encoding="utf-8") as f:
        f.write("Chrox %s (%s profile), kernel written in Fascon 1.0, boot loader Limine %s\n" % (VERSION, args.profile, args.limine_version))
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    run([xorriso, "-as", "mkisofs", "-R", "-r", "-J", "-V", "CHROX_%s" % VERSION.replace(".", "_"),
         "-b", "boot/limine/limine-bios-cd.bin", "-no-emul-boot", "-boot-load-size", "4", "-boot-info-table",
         "-hfsplus", "-apm-block-size", "2048", "--efi-boot", "boot/limine/limine-uefi-cd.bin", "-efi-boot-part",
         "--efi-boot-image", "--protective-msdos-label", iso, "-o", out])
    if args.limine_tool:
        log("limine bios-install (your limine host tool: %s)" % args.limine_tool)
        run([args.limine_tool, "bios-install", out])
    else:
        log("note: `limine bios-install %s` was not run (only needed to boot from a USB stick on a legacy BIOS PC)" % os.path.basename(out))
    with open(out + ".sha256", "w", encoding="utf-8") as f:
        f.write("%s  %s\n" % (sha256(out), os.path.basename(out)))
    log("ISO: %s (%.1f MiB)" % (os.path.relpath(out, ROOT), os.path.getsize(out) / 1048576.0))
    return out


def main():
    ap = argparse.ArgumentParser(description="Build the Chrox %s ISO (UEFI + BIOS, Limine)" % VERSION)
    ap.add_argument("--profile", choices=["oss-public", "personal"], default="oss-public")
    ap.add_argument("--kernel", default=os.path.join(ROOT, "chrox", "kernel"))
    ap.add_argument("--fascon", default=None)
    ap.add_argument("--debug", action="store_true", help="keep DWARF debug information in chrox.elf (for llvm-symbolizer)")
    ap.add_argument("--out", default=None)
    ap.add_argument("--limine-dir", default=None)
    ap.add_argument("--limine-version", default="11.4.1")
    ap.add_argument("--limine-tool", default=None, help="your own limine host tool, to run `limine bios-install`")
    ap.add_argument("--resolution", default="1280x800")
    ap.add_argument("--cores", type=int, default=64)
    ap.add_argument("--march", default="x86-64-v2", help="baseline for the whole kernel; AVX2 / AVX-512 paths are dispatched at run time")
    ap.add_argument("--assets-dir", default=None)
    ap.add_argument("--font", default=None, help="the source font of the glyph atlas (default: Noto Sans Mono CJK JP)")
    ap.add_argument("--personal-dir", default="~/.chrox/personal")
    ap.add_argument("--offline", action="store_true")
    ap.add_argument("--cmdline", default="")
    ap.add_argument("--timeout", type=int, default=3)
    args = ap.parse_args()
    if args.cores < 1 or args.cores > 64:
        die("--cores must be 1..64")
    if not args.out:
        args.out = os.path.join(ROOT, "build", "chrox-oss.iso" if args.profile == "oss-public" else "chrox-personal.iso")
    work = os.path.join(ROOT, "build", "chrox-" + args.profile)
    os.makedirs(work, exist_ok=True)
    elf = build_kernel(args, work)
    make_iso(args, elf, work)


if __name__ == "__main__":
    main()
