#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Make the Chrox glyph atlas (CHXF) from an OpenType font (Noto Sans Mono CJK JP, SIL Open Font License 1.1).

  python3 tools/chrox/mkfont_cjk.py <font.otf|font.ttc[#index]> <out.chxf>

The atlas holds anti-aliased 8-bit alpha glyphs in 16-pixel cells: ASCII and Latin-1 (half width, 8 px), kana, CJK
symbols, full-width forms, box drawing and every character of JIS X 0208 (level 1 and 2 kanji). The Chrox kernel reads
it through an `mmio asset_font` region (zero-copy, mapped by the BSP) and blends the alpha onto the screen.

Layout (little-endian):
  0   "CHXF"            4   u16 version = 1     6   u16 cell height = 16     8   u32 glyph count
  12  u32 index offset  16  u32 widths offset   20  u32 data offset          24  u32 bytes per glyph = 256
  64  u16 index[65536]  glyph number of each BMP code point (0 = not in the atlas: draw glyph 0, an empty box)
      u8  width[count]  8 (half width) or 16 (full width)
      data: count x 16 rows x 16 alpha bytes (half-width glyphs use the left 8 columns)

Pillow is used only on the build machine; nothing of it goes into the image.
"""
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

CELL = 16


def charset():
    cps = set(range(0x20, 0x7F)) | set(range(0xA0, 0x100))
    cps |= set(range(0x3000, 0x3040)) | set(range(0x3040, 0x30A0)) | set(range(0x30A0, 0x3100))
    cps |= set(range(0xFF01, 0xFF61)) | set(range(0xFF61, 0xFFA0)) | set(range(0x2500, 0x2580))
    cps |= set(range(0x2190, 0x2200)) | {0x2026, 0x2025, 0x2018, 0x2019, 0x201C, 0x201D, 0x203B, 0x2116, 0x2121, 0x00B7, 0x25A0, 0x25A1, 0x25B2, 0x25B3, 0x25BC, 0x25BD, 0x25C6, 0x25C7, 0x25CB, 0x25CF, 0x25CE, 0x2605, 0x2606, 0x266A}
    # JIS X 0208 through EUC-JP: rows 0xA1-0xFE x columns 0xA1-0xFE
    for b1 in range(0xA1, 0xFF):
        for b2 in range(0xA1, 0xFF):
            try:
                ch = bytes([b1, b2]).decode("euc_jp")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1:
                cps.add(ord(ch))
    return sorted(c for c in cps if c < 0x10000)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    spec, out = sys.argv[1], sys.argv[2]
    idx = 0
    if "#" in spec:
        spec, i = spec.rsplit("#", 1)
        idx = int(i)
    elif spec.endswith(".ttc"):
        # Noto Sans CJK collections: face 5 is Noto Sans Mono CJK JP
        idx = 5
    font = ImageFont.truetype(spec, 15, index=idx)
    asc, desc = font.getmetrics()
    base = min(CELL - 2, max(10, (CELL * asc) // (asc + desc)))
    cps = charset()
    index = [0] * 65536
    widths = [16]
    data = [bytes(CELL * CELL)]  # glyph 0: empty (callers draw a box for it)
    for cp in cps:
        ch = chr(cp)
        w = 8 if (cp < 0x2E80 and cp not in range(0x2500, 0x2580) and cp not in range(0x2190, 0x2200) and cp < 0x3000) or (0xFF61 <= cp < 0xFFA0) else 16
        if cp in range(0x2500, 0x2580):
            w = 8
        img = Image.new("L", (CELL, CELL), 0)
        d = ImageDraw.Draw(img)
        try:
            bbox = font.getbbox(ch, anchor="ls")
        except Exception:  # noqa: BLE001
            continue
        if bbox[2] - bbox[0] <= 0 and cp != 0x20 and cp != 0x3000:
            continue
        adv = font.getlength(ch)
        x = (w - adv) / 2.0
        d.text((x, base), ch, fill=255, font=font, anchor="ls")
        index[cp] = len(data)
        widths.append(w)
        data.append(img.tobytes())
    count = len(data)
    hdr = bytearray(64)
    index_off = 64
    widths_off = index_off + 65536 * 2
    data_off = (widths_off + count + 63) & ~63
    struct.pack_into("<4sHHIIIII", hdr, 0, b"CHXF", 1, CELL, count, index_off, widths_off, data_off, CELL * CELL)
    blob = bytearray(hdr)
    blob += struct.pack("<65536H", *index)
    blob += bytes(widths)
    blob += bytes(data_off - len(blob))
    for g in data:
        blob += g
    with open(out, "wb") as f:
        f.write(blob)
    print("CHXF: %d glyphs (%d code points requested), %d bytes, baseline %d, face %d" % (count, len(cps), len(blob), base, idx))


if __name__ == "__main__":
    main()
