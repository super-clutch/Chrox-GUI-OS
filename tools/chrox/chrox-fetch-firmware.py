#!/usr/bin/env python3
# Chrox 1.0: chrox-fetch-firmware — fetch vendor firmware that may not be redistributed, from its official source, onto
# the user's own machine, and check every file against a pinned SHA-256 before it is used.
#
#   python3 tools/chrox/chrox-fetch-firmware.py --list
#   python3 tools/chrox/chrox-fetch-firmware.py --dest firmware/
#
# The oss-public ISO never contains such firmware. Chrox 1.0 has no driver that needs vendor firmware (its network card
# is the Intel e1000 / e1000e, which needs none; there is no Wi-Fi, Bluetooth or GPU driver yet), so the manifest below is
# empty on purpose: the tool and its checks are in place for the drivers that will need firmware.
#
# 日本語: 再配布に制限のあるファームウェアを、公式の配布元から利用者自身のマシンへ取得し、固定した SHA-256 で検査する道具。
# oss-public の ISO には決して入れない。Chrox 1.0 にはファームウェアの要るドライバがない（e1000 / e1000e は不要、Wi-Fi・
# Bluetooth・GPU のドライバはまだない）ため、一覧は意図して空。ドライバが加わったときに、この一覧へ項目を足す。
import argparse
import hashlib
import os
import sys
import urllib.request

# each entry: {"name": ..., "driver": ..., "url": official source, "sha256": pinned hash, "license": ..., "dest": file name}
MANIFEST = []


def main():
    ap = argparse.ArgumentParser(description="fetch vendor firmware for Chrox from its official source (SHA-256 checked)")
    ap.add_argument("--dest", default="firmware")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    if a.list or not MANIFEST:
        if not MANIFEST:
            print("chrox-fetch-firmware: Chrox 1.0 has no driver that needs vendor firmware; nothing to fetch.")
            print("(e1000 / e1000e need none; Wi-Fi, Bluetooth and GPU drivers are not implemented yet)")
        for m in MANIFEST:
            print("%-24s %-14s %s (%s)" % (m["name"], m["driver"], m["url"], m["license"]))
        return 0
    os.makedirs(a.dest, exist_ok=True)
    bad = 0
    for m in MANIFEST:
        print("fetching %s from %s" % (m["name"], m["url"]))
        with urllib.request.urlopen(m["url"], timeout=60) as r:
            data = r.read()
        got = hashlib.sha256(data).hexdigest()
        if got != m["sha256"]:
            print("  SHA-256 mismatch (%s, expected %s): not written" % (got, m["sha256"]))
            bad += 1
            continue
        with open(os.path.join(a.dest, m["dest"]), "wb") as f:
            f.write(data)
        print("  ok, %d bytes, license: %s" % (len(data), m["license"]))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
