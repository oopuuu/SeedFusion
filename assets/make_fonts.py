#!/usr/bin/env python3
"""Pre-render SeedSwap's UI fonts into 8-bit alpha atlases as C source.

Latin comes from the bundled Ubuntu variable font; any codepoint it lacks
(currently the Simplified Chinese glyphs in the translated UI) falls back to
Microsoft YaHei on the build machine.

    python assets/make_fonts.py   (from seedswap/)
writes source/font_data.c and source/font_data.h.
"""
from pathlib import Path

from PIL import Image, ImageFont

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
PRIMARY = HERE / "fonts" / "Ubuntu[wdth,wght].ttf"
FALLBACK = Path(r"C:\Windows\Fonts\msyh.ttc")
FALLBACK_BOLD = Path(r"C:\Windows\Fonts\msyhbd.ttc")
OUT_C = ROOT / "source" / "font_data.c"
OUT_H = ROOT / "source" / "font_data.h"

# (enum name, pixel size, weight axis value, carry the whole common hanzi set)
FACES = [
    ("FONT_SMALL", 19, 400, True),
    ("FONT_BODY", 23, 400, True),
    ("FONT_BODY_BOLD", 23, 600, True),
    ("FONT_TITLE", 28, 700, True),
    ("FONT_HERO", 40, 700, False),
    ("FONT_HEAD", 32, 400, False),
]
EXTRA = ([0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x2122,
          0x2190, 0x2191, 0x2192, 0x2193, 0x2713, 0x2715, 0x25B6, 0x25CF]
         # Japanese titles and CJK punctuation show up in game names
         + list(range(0x3041, 0x3097))                      # hiragana
         + list(range(0x30A1, 0x30FB)) + [0x30FB, 0x30FC]   # katakana, middle dot, long mark
         + [0x3000, 0x3001, 0x3002, 0x3005, 0x3008, 0x3009, 0x300A, 0x300B,
            0x300C, 0x300D, 0x300E, 0x300F, 0x3010, 0x3011, 0x3014, 0x3015,
            0x301C, 0x2015, 0x203B, 0x3013]
         + list(range(0xFF01, 0xFF5F)) + [0xFFE5])          # fullwidth forms, yen
CODEPOINTS = list(range(0x20, 0x7F)) + list(range(0xA0, 0x100)) + EXTRA
ATLAS_W = 512


def gb2312_level1():
    """The 3755 level-1 hanzi of GB2312 (its 16-55 qu zones).

    Reading them back out of the codec keeps the set exact without shipping a
    word list, and it is the same "common characters" cut the standard uses.
    """
    cps = set()
    for hi in range(0xB0, 0xD8):
        for lo in range(0xA1, 0xFF):
            try:
                cps.add(ord(bytes([hi, lo]).decode("gb2312")))
            except UnicodeDecodeError:
                pass
    return cps


HANZI = sorted(gb2312_level1())


def collect_cjk():
    """Every non-ASCII codepoint used by the translated sources."""
    cps = set()
    for p in (ROOT / "source").rglob("*.c"):
        if p.name == "font_data.c":
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for ch in text:
            if ord(ch) >= 0x80:
                cps.add(ord(ch))
    return sorted(cps)


def has_glyph(font, cp):
    if cp == 0x20 or cp == 0xA0:
        return True

    def raw(c):
        m = font.getmask(c)
        return (m.size, bytes(m))

    return raw(chr(cp)) != raw(chr(0xE000))


def load_primary(size, weight):
    f = ImageFont.truetype(str(PRIMARY), size)
    f.set_variation_by_axes([100, weight])
    return f


def load_fallback(size, bold):
    path = FALLBACK_BOLD if bold else FALLBACK
    return ImageFont.truetype(str(path), size)


BASELINE_SAMPLE = "内存缓冲已预留说明转换至安装卡上剩要够文件夹拖进"


def fallback_shift(primary, fallback, ascent):
    """How far the CJK face sits low against the Latin baseline.

    Both faces hand back glyph offsets measured from their own ascender top, and
    Microsoft YaHei has a taller one, so Chinese ink ended up several pixels
    below the digits it shares a line with. Measured on real glyphs: the median
    ink bottom against the Latin baseline, which is where CJK belongs.
    """
    bottoms = []
    for ch in BASELINE_SAMPLE:
        mask, offset = fallback.getmask2(ch, mode="L")
        if mask.size[1]:
            bottoms.append(offset[1] + mask.size[1])
    if not bottoms:
        return 0
    bottoms.sort()
    return bottoms[len(bottoms) // 2] - ascent


def render_face(size, weight, bold, wide):
    primary = load_primary(size, weight)
    fallback = load_fallback(size, bold)
    ascent, descent = primary.getmetrics()
    shift = fallback_shift(primary, fallback, ascent)
    cps = set(CODEPOINTS) | set(collect_cjk())
    if wide:
        cps |= set(HANZI)
    glyphs, bitmaps = [], []
    for cp in sorted(cps):
        from_primary = has_glyph(primary, cp)
        src = primary if from_primary else fallback
        mask, offset = src.getmask2(chr(cp), mode="L")
        w, h = mask.size
        img = Image.frombytes("L", (w, h), bytes(mask)) if w and h else None
        adv = round(src.getlength(chr(cp)))
        glyphs.append([cp, 0, 0, w, h, offset[0], offset[1] - (0 if from_primary else shift), adv])
        bitmaps.append(img)
    x = y = shelf = 0
    for g, img in zip(glyphs, bitmaps):
        w, h = g[3], g[4]
        if x + w + 1 > ATLAS_W:
            x, y, shelf = 0, y + shelf + 1, 0
        g[1], g[2] = x, y
        x += w + 1
        shelf = max(shelf, h)
    atlas_h = y + shelf + 1
    atlas = Image.new("L", (ATLAS_W, atlas_h), 0)
    for g, img in zip(glyphs, bitmaps):
        if img is not None:
            atlas.paste(img, (g[1], g[2]))
    return {"size": size, "ascent": ascent, "descent": descent,
            "line": ascent + descent + max(2, size // 6),
            "glyphs": glyphs, "atlas": atlas.tobytes(), "atlas_h": atlas_h}


def c_bytes(data, per_line=24):
    rows = []
    for i in range(0, len(data), per_line):
        rows.append(",".join(str(b) for b in data[i:i + per_line]))
    return ",\n".join(rows)


def main():
    faces = [(name, render_face(size, weight, weight >= 600, wide)) for name, size, weight, wide in FACES]
    h = ["// Generated by assets/make_fonts.py; do not edit.",
         "#pragma once", "#include <stdint.h>", "",
         "typedef struct { uint32_t cp; uint16_t x, y, w, h; int16_t xoff, yoff, adv; } FontGlyph;",
         "typedef struct { int size, ascent, descent, line, count, atlas_w, atlas_h;",
         "                 const FontGlyph *glyphs; const uint8_t *atlas; } FontFace;",
         "", "enum {"] + [f"    {name}," for name, _ in faces] + ["    FONT_COUNT", "};", "",
         "extern const FontFace font_faces[FONT_COUNT];", ""]
    OUT_H.write_text("\n".join(h), encoding="ascii", newline="\n")
    c = ["// Generated by assets/make_fonts.py from Ubuntu + Microsoft YaHei; do not edit.",
         '#include "font_data.h"', ""]
    for i, (name, f) in enumerate(faces):
        c.append(f"static const uint8_t atlas_{i}[{len(f['atlas'])}] = {{\n{c_bytes(f['atlas'])}\n}};")
        rows = ",\n".join("{%d,%d,%d,%d,%d,%d,%d,%d}" % tuple(g) for g in f["glyphs"])
        c.append(f"static const FontGlyph glyphs_{i}[{len(f['glyphs'])}] = {{\n{rows}\n}};")
    c.append("const FontFace font_faces[FONT_COUNT] = {")
    for i, (name, f) in enumerate(faces):
        c.append(f"    {{{f['size']}, {f['ascent']}, {f['descent']}, {f['line']}, {len(f['glyphs'])}, {ATLAS_W}, "
                 f"{f['atlas_h']}, glyphs_{i}, atlas_{i}}},  // {name}")
    c.append("};")
    OUT_C.write_text("\n".join(c) + "\n", encoding="ascii", newline="\n")
    for name, f in faces:
        print(f"{name}: {f['size']}px, {len(f['glyphs'])} glyphs, atlas {ATLAS_W}x{f['atlas_h']}")


if __name__ == "__main__":
    main()
