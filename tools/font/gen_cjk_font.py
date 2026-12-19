#!/usr/bin/env python3
# =====================================================================
#  gen_cjk_font.py - build the ring-3 CJK bitmap table from the sources
# ---------------------------------------------------------------------
#  The payload layer is freestanding: no libc, no FreeType, no font file.
#  Chinese therefore ships as a MONOCHROME BITMAP TABLE that is generated
#  here and compiled into every payload (packages/payload_common).
#
#  Why generate instead of hand-authoring: the character set is derived
#  from the strings that actually exist in the tree, so a new label can
#  never silently render as blanks.  Run it after editing any UI string.
#
#  Usage (Windows Python with Pillow; msyh.ttc ships with Windows):
#      python tools/font/gen_cjk_font.py
#      python tools/font/gen_cjk_font.py --check     # exit 1 if stale
#
#  Output: packages/payload_common/nexfont_cjk_data.h
#      two sizes per glyph, both 1 bit per pixel, row-major, MSB = left
#        16x16  ... window titles, desktop icon labels
#        12x12  ... menus, taskbar, window body text
# =====================================================================
import argparse
import glob
import os
import re
import sys
from pathlib import Path

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install pillow")

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "packages" / "payload_common" / "nexfont_cjk_data.h"

FONT_CANDIDATES = [
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msyhl.ttc",
    r"C:\Windows\Fonts\simhei.ttf",
    "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
]

# Sources whose string literals end up on screen.
SCAN_GLOBS = [
    "packages/apps/*/payload/*.c",
    "packages/payload_common/*.h",
    "src/pkg/pkgexec.cpp",      # window title bar (kernel-side renderer)
    "src/gui/gui_legacy.cpp",   # guest window frame ("Linux 终端")
]

# Always present: punctuation that the UI writes next to Chinese text.
# ASCII lives in the 5x7 table, so it is deliberately NOT listed here --
# a fullwidth digit per character would double the table for nothing.
# Punctuation the UI uses but no string literal necessarily contains as a
# standalone token: the middle dot separates a volume id from its state
# ("FAT32 · 只读") and the ideographic space pads chip labels.
EXTRA = "，。：、（）！？　·"

CJK = re.compile(r"[\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]")

# Only STRING LITERALS are scanned.  Comments in this tree are largely
# Chinese prose; treating them as UI text would pull in hundreds of glyphs
# that never reach the screen and blow the payload size for nothing.
#
# A hand-written scanner, not a regex: character constants like '"' and
# escaped quotes inside literals desynchronise a naive "[^"]*" match, which
# silently DROPPED whole labels from the table (the start button rendered
# its second glyph as a missing-glyph box).
def literals(text):
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            i = text.find("\n", i)
            if i < 0:
                break
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif c == '"':
            i += 1
            buf = []
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    buf.append(text[i:i + 2]); i += 2; continue
                if text[i] == '"':
                    i += 1
                    break
                buf.append(text[i]); i += 1
            out.append("".join(buf))
        elif c == "'":
            # character constant: skip, it can hold a quote
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2; continue
                if text[i] == "'":
                    i += 1
                    break
                i += 1
        else:
            i += 1
    return out


def pick_font():
    for p in FONT_CANDIDATES:
        if os.path.exists(p):
            return p
    sys.exit("no CJK font found; tried:\n  " + "\n  ".join(FONT_CANDIDATES))


def collect():
    chars = set(EXTRA)
    for pat in SCAN_GLOBS:
        for path in glob.glob(str(ROOT / pat)):
            try:
                text = Path(path).read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for lit in literals(text):
                chars.update(CJK.findall(lit))
    return sorted(chars)


def bitmap(ch, font_path, px):
    """Monochrome px*px bit rows, MSB = leftmost pixel."""
    size = px
    font = ImageFont.truetype(font_path, size)
    img = Image.new("L", (px + 4, px + 4), 0)
    d = ImageDraw.Draw(img)
    # anchor "mm" centres the ink box, which keeps punctuation from
    # hugging the left edge and stops CJK from clipping at the top.
    d.text(((px + 4) / 2, (px + 4) / 2), ch, fill=255, font=font, anchor="mm")
    # centre-crop back to px x px
    left = (img.width - px) // 2
    top = (img.height - px) // 2
    img = img.crop((left, top, left + px, top + px))
    px_data = img.load()
    rows = []
    for y in range(px):
        v = 0
        for x in range(px):
            if px_data[x, y] >= 110:
                v |= 1 << (px - 1 - x)
        rows.append(v)
    return rows


def emit(chars, font_path):
    lines = []
    lines.append("/* GENERATED by tools/font/gen_cjk_font.py -- do not edit.")
    lines.append(" * Source font: %s" % os.path.basename(font_path))
    lines.append(" * %d glyphs, 16x16 and 12x12, 1 bit/pixel, MSB = left.")
    lines.append(" * Rerun the generator after changing any UI string. */")
    lines.append("#ifndef NEXFONT_CJK_DATA_H")
    lines.append("#define NEXFONT_CJK_DATA_H")
    lines.append("")
    lines.append("typedef struct NxCjkGlyph {")
    lines.append("    unsigned short cp;              /* Unicode code point      */")
    lines.append("    unsigned short r16[16];         /* 16x16 rows, MSB = left  */")
    lines.append("    unsigned short r12[12];         /* 12x12 rows, MSB = left  */")
    lines.append("} NxCjkGlyph;")
    lines.append("")
    lines.append("static const NxCjkGlyph NX_CJK[] = {")
    for ch in chars:
        b16 = bitmap(ch, font_path, 16)
        b12 = bitmap(ch, font_path, 12)
        lines.append("    {0x%04X, {%s}," % (
            ord(ch), ",".join("0x%04X" % v for v in b16)))
        lines.append("     {%s}}," % ",".join("0x%04X" % v for v in b12))
    lines.append("};")
    lines.append("#define NX_CJK_N (int)(sizeof(NX_CJK)/sizeof(NX_CJK[0]))")
    lines.append("")
    lines.append("#endif /* NEXFONT_CJK_DATA_H */")
    lines.append("")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true",
                    help="exit 1 when the header is missing or stale")
    args = ap.parse_args()

    font_path = pick_font()
    chars = collect()
    header = emit(chars, font_path)

    if args.check:
        old = OUT.read_text(encoding="utf-8") if OUT.exists() else ""
        if old != header:
            sys.exit("nexfont_cjk_data.h is STALE (rerun the generator)")
        print("nexfont_cjk_data.h up to date (%d glyphs)" % len(chars))
        return

    OUT.write_text(header, encoding="utf-8")
    print("wrote %s: %d glyphs, %d bytes"
          % (OUT.relative_to(ROOT), len(chars),
             len(header.encode("utf-8"))))


if __name__ == "__main__":
    main()
