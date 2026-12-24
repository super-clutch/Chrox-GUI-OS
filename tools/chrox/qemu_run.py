#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run a Chrox ISO in QEMU and drive it from a script (serial markers, screenshots, keys, mouse) over QMP.

  python3 tools/chrox/qemu_run.py --iso build/chrox-oss.iso [--uefi] [--smp 4] [--mem 2G]
         [--nic e1000|e1000e|virtio] [--hostfwd tcp::5555-:80] [--nvme disk.img] [--audio out.wav] [--timeout 120]
         [--step wait:CHROX-DESKTOP-READY] [--step shot:desk.png] [--step key:ctrl-alt-t] [--step type:help]
         [--step mouse:640,400] [--step click] [--step sleep:2] [--step quit]

Steps run in order. `wait:TEXT` waits until TEXT appears on the serial console; `shot:F` writes a PNG screenshot;
`key:K` sends one key combination (QEMU qcode names joined by -); `type:TEXT` types text; `mouse:X,Y` moves the
pointer to absolute coordinates of the guest screen (PS/2 mouse: relative steps); `click` / `rclick` press a button.
The exit status is 0 when every step succeeded (and the guest did not report a panic), 1 otherwise.
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

QCODE = {" ": "spc", "\n": "ret", "-": "minus", "=": "equal", ".": "dot", ",": "comma", "/": "slash", ";": "semicolon",
         "'": "apostrophe", "[": "bracket_left", "]": "bracket_right", "\\": "backslash", "`": "grave_accent"}
SHIFTED = {"_": "minus", "+": "equal", ">": "dot", "<": "comma", "?": "slash", ":": "semicolon", "\"": "apostrophe",
           "{": "bracket_left", "}": "bracket_right", "|": "backslash", "~": "grave_accent", "!": "1", "@": "2",
           "#": "3", "$": "4", "%": "5", "^": "6", "&": "7", "*": "8", "(": "9", ")": "0"}


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(200):
            try:
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.05)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            line = self.f.readline()
            if not line:
                return None
            r = json.loads(line)
            if "return" in r or "error" in r:
                return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default=None, help="boot this ISO (left out: boot from the disk only)")
    ap.add_argument("--vars", default=None, help="UEFI variable store to use and keep (created from OVMF_VARS when missing)")
    ap.add_argument("--uefi", action="store_true")
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--mem", default="2G")
    ap.add_argument("--machine", default="q35")
    ap.add_argument("--nic", default=None)
    ap.add_argument("--hostfwd", action="append", default=[], help="slirp port forward, e.g. tcp::5555-:80")
    ap.add_argument("--nvme", default=None)
    ap.add_argument("--audio", default=None)
    ap.add_argument("--extra", action="append", default=[])
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--step", action="append", default=[])
    ap.add_argument("--log", default=None)
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="chrox-qemu-")
    qmp_path = os.path.join(tmp, "qmp.sock")
    cmd = ["qemu-system-x86_64", "-M", a.machine, "-cpu", "max", "-m", a.mem, "-smp", str(a.smp),
           "-serial", "stdio", "-display", "none", "-no-reboot",
           "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-qmp", "unix:%s,server=on,wait=off" % qmp_path]
    if a.iso:
        cmd += ["-cdrom", a.iso, "-boot", "d"]
    if a.uefi:
        vars_fd = a.vars or os.path.join(tmp, "vars.fd")
        if not os.path.isfile(vars_fd):
            shutil.copyfile("/usr/share/OVMF/OVMF_VARS_4M.fd", vars_fd)
        cmd += ["-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
                "-drive", "if=pflash,format=raw,file=" + vars_fd]
    if a.nic:
        model = {"e1000": "e1000", "e1000e": "e1000e", "virtio": "virtio-net-pci"}.get(a.nic, a.nic)
        fwd = "".join(",hostfwd=" + h for h in a.hostfwd)
        cmd += ["-netdev", "user,id=n0" + fwd, "-device", "%s,netdev=n0" % model]
    else:
        cmd += ["-nic", "none"]
    if a.nvme:
        cmd += ["-drive", "file=%s,if=none,id=nv0,format=raw" % a.nvme, "-device", "nvme,serial=chrox0,drive=nv0"]
    if a.audio:
        # mixing-engine=off: the WAV file gets the exact samples of the stream (format and rate of the guest), so a
        # bit-perfect claim can be checked byte for byte
        cmd += ["-audiodev", "wav,id=snd0,path=%s,out.mixing-engine=off" % a.audio, "-device", "intel-hda",
                "-device", "hda-output,audiodev=snd0"]
    for e in a.extra:
        cmd += e.split()
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = []
    lock = threading.Lock()

    def reader():
        buf = b""
        while True:
            ch = p.stdout.read(1)
            if not ch:
                break
            buf += ch
            if ch == b"\n":
                line = buf.decode("utf-8", "replace")
                buf = b""
                with lock:
                    out.append(line)
                if not a.quiet:
                    sys.stdout.write(line)
                    sys.stdout.flush()
        if buf:
            with lock:
                out.append(buf.decode("utf-8", "replace"))
    t = threading.Thread(target=reader, daemon=True)
    t.start()
    qmp = Qmp(qmp_path)
    deadline = time.time() + a.timeout
    ok = True
    mouse = [0, 0]

    def text():
        with lock:
            return "".join(out)

    def key(combo):
        keys = [{"type": "qcode", "data": k} for k in combo.split("-")] if combo not in ("minus",) else [{"type": "qcode", "data": "minus"}]
        qmp.cmd("send-key", keys=keys, **{"hold-time": 40})
        time.sleep(0.06)
    def run_steps():
        nonlocal ok, mouse
        for st in a.step:
            kind, _, arg = st.partition(":")
            if kind == "wait":
                # several alternatives may be given, separated by "|"
                alts = [x for x in arg.split("|") if x]
                seen = False
                while time.time() < deadline and p.poll() is None:
                    if any(x in text() for x in alts):
                        seen = True
                        break
                    time.sleep(0.1)
                if not seen and any(x in text() for x in alts):
                    seen = True
                if not seen:
                    print("\n[qemu_run] timed out waiting for %r" % arg)
                    ok = False
                    break
            elif kind == "shot":
                r = qmp.cmd("screendump", filename=os.path.abspath(arg), format="png")
                if not r or "error" in r:
                    print("[qemu_run] screendump failed: %s" % r)
                    ok = False
                else:
                    time.sleep(0.2)
                    print("[qemu_run] screenshot %s" % arg)
            elif kind == "key":
                key(arg)
            elif kind == "type":
                for ch in arg.replace("\\n", "\n"):
                    if ch.isalpha() and ch.isupper():
                        key("shift-" + ch.lower())
                    elif ch in SHIFTED:
                        key("shift-" + SHIFTED[ch])
                    elif ch.isalnum():
                        key(ch)
                    elif ch in QCODE:
                        key(QCODE[ch])
            elif kind == "mouse":
                x, y = [int(v) for v in arg.split(",")]
                dx, dy = x - mouse[0], y - mouse[1]
                # PS/2 mice move in relative steps: send in chunks so no single step overflows the 9-bit delta
                while dx or dy:
                    sx = max(-60, min(60, dx))
                    sy = max(-60, min(60, dy))
                    qmp.cmd("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": sx}},
                                                        {"type": "rel", "data": {"axis": "y", "value": sy}}])
                    dx -= sx
                    dy -= sy
                    time.sleep(0.02)
                mouse = [x, y]
            elif kind in ("click", "rclick"):
                b = "left" if kind == "click" else "right"
                qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": b}}])
                time.sleep(0.08)
                qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": b}}])
                time.sleep(0.08)
            elif kind == "home":
                # push the pointer into the top-left corner, then consider it at (0, 0)
                for _ in range(40):
                    qmp.cmd("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": -100}},
                                                        {"type": "rel", "data": {"axis": "y", "value": -100}}])
                    time.sleep(0.01)
                mouse = [0, 0]
            elif kind == "sleep":
                time.sleep(float(arg))
            elif kind == "connect":
                # open a TCP connection from the host (port forwards: --hostfwd), send a line, report what happened
                import socket
                host, _, port = arg.rpartition(":")
                try:
                    c = socket.create_connection((host or "127.0.0.1", int(port)), timeout=3)
                    c.sendall(b"hello from the host\r\n")
                    c.settimeout(3)
                    try:
                        got = c.recv(100)
                    except OSError:
                        got = b"(no answer)"
                    c.close()
                    print("[qemu_run] connect %s: %r" % (arg, got))
                except OSError as e:
                    print("[qemu_run] connect %s: %s" % (arg, e))
            elif kind == "quit":
                qmp.cmd("quit")
                break
            elif kind == "exit":
                while time.time() < deadline and p.poll() is None:
                    time.sleep(0.1)
            else:
                print("[qemu_run] unknown step %r" % st)
                ok = False

    try:
        run_steps()
    except (BrokenPipeError, ConnectionResetError, OSError) as e:
        print("\n[qemu_run] QEMU is gone (%s): exit status %s" % (e.__class__.__name__, p.poll()))
        ok = False
    if p.poll() is None:
        try:
            qmp.cmd("quit")
        except Exception:  # noqa: BLE001
            pass
    try:
        p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
    t.join(timeout=2)
    full = text()
    if a.log:
        with open(a.log, "w", encoding="utf-8") as f:
            f.write(full)
    if "CHROX PANIC" in full or "CPU EXCEPTION" in full:
        ok = False
    shutil.rmtree(tmp, ignore_errors=True)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
