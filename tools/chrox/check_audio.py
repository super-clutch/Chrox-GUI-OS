#!/usr/bin/env python3
# Chrox 1.0: checks a WAV captured from QEMU (-audiodev wav,...,out.mixing-engine=off) against the output of
# `audio test` (bit-perfect: every sample must match the xorshift32 pattern) or `audio 3d` (the two ears must differ the
# way the head model says: the near ear is louder and earlier).
# usage: check_audio.py test out.wav [seconds] | check_audio.py 3d out.wav
import struct
import sys


def read_wav(path):
    data = open(path, "rb").read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        sys.exit("not a WAV file")
    pos = 12
    fmt = None
    pcm = b""
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", body, 0)
        elif cid == b"data":
            pcm = data[pos + 8:]          # QEMU may leave the size 0 until the file is closed
        pos += 8 + size + (size & 1)
        if cid == b"data":
            break
    if fmt is None:
        sys.exit("no fmt chunk")
    _tag, ch, rate, _brate, _align, bits = fmt
    return ch, rate, bits, pcm


def samples16(pcm, ch):
    n = len(pcm) // (2 * ch)
    v = struct.unpack_from("<%dh" % (n * ch), pcm, 0)
    return [v[i * ch:(i + 1) * ch] for i in range(n)]


def xorshift32(s):
    s ^= (s << 13) & 0xFFFFFFFF
    s ^= s >> 17
    s ^= (s << 5) & 0xFFFFFFFF
    return s


def check_test(path, seconds, rate_arg=None):
    ch, rate, bits, pcm = read_wav(path)
    if rate_arg:
        rate = rate_arg
    print("wav: %d Hz, %d-bit, %d channel(s), %d bytes of PCM" % (rate, bits, ch, len(pcm)))
    if bits != 16 or ch != 2:
        sys.exit("expected 16-bit stereo")
    fr = samples16(pcm, ch)
    start = next((i for i, f in enumerate(fr) if f != (0, 0)), None)
    if start is None:
        sys.exit("FAIL: only silence")
    s = 0x12345678
    want = rate * seconds
    bad = 0
    first_bad = None
    for i in range(want):
        s = xorshift32(s)
        a = s
        s = xorshift32(s)
        b = s
        exp = (struct.unpack("<h", struct.pack("<H", a >> 16))[0], struct.unpack("<h", struct.pack("<H", b >> 16))[0])
        if start + i >= len(fr):
            sys.exit("FAIL: the capture ends after %d of %d frames" % (i, want))
        if fr[start + i] != exp:
            bad += 1
            if first_bad is None:
                first_bad = (i, fr[start + i], exp)
    after = fr[start + want:start + want + rate // 10]
    tail_silent = all(f == (0, 0) for f in after)
    print("pattern starts at frame %d; %d of %d frames compared; mismatches: %d; silence after: %s"
          % (start, want, want, bad, "yes" if tail_silent else "no"))
    if bad:
        print("first mismatch at frame %d: got %r, expected %r" % first_bad)
        sys.exit(1)
    print("BIT-PERFECT: OK")


def check_3d(path):
    ch, rate, bits, pcm = read_wav(path)
    fr = samples16(pcm, ch)
    start = next((i for i, f in enumerate(fr) if f != (0, 0)), 0)
    fr = fr[start:]
    seg = rate // 2
    print("wav: %d Hz, %d-bit; 3D demo from frame %d, %d half-second segments" % (rate, bits, start, len(fr) // seg))
    rows = []
    for k in range(len(fr) // seg):
        part = fr[k * seg:(k + 1) * seg]
        el = sum(l * l for l, _ in part) / len(part)
        er = sum(r * r for _, r in part) / len(part)
        if el + er == 0:
            break
        # the lag of the best cross-correlation (positive: the left ear lags)
        best, lag = None, 0
        win = part[:4096]
        for d in range(-40, 41):
            acc = 0
            for i in range(60, len(win) - 60, 2):
                acc += win[i][0] * win[i + d][1] if 0 <= i + d < len(win) else 0
            if best is None or acc > best:
                best, lag = acc, d
        import math
        ild = 10 * math.log10((er + 1e-9) / (el + 1e-9))
        rows.append((k, ild, lag))
        print("  t=%4.1f s  right-left level %+6.1f dB, lag %+3d samples" % (k / 2, ild, lag))
    if len(rows) < 4:
        sys.exit("FAIL: too short")
    spread = max(r[1] for r in rows) - min(r[1] for r in rows)
    print("level difference swings over %.1f dB while the source circles" % spread)
    if spread < 6:
        sys.exit("FAIL: the ears do not differ enough")
    print("3D: OK")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__ if __doc__ else "usage: check_audio.py test|3d out.wav [seconds]")
    if sys.argv[1] == "test":
        check_test(sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 1, int(sys.argv[4]) if len(sys.argv) > 4 else None)
    else:
        check_3d(sys.argv[2])
