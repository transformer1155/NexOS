#!/usr/bin/env python3
"""make_demo_media.py -- build a self-contained audio/video clip for NexOS.

WHY A PRIVATE CONTAINER
-----------------------
NexOS has no libav, no libc, and a 698 KiB hole left on the SFS volume, so
the player decodes exactly one format: NV2, defined here and in
packages/apps/player/payload/player.c together.  Everything is little
endian, the frame table comes first so the player can seek without walking
QOI blobs, and the PCM track sits after the frames so a video-only clip is
just a header with pcm_bytes = 0.

    off  size  field
    0    4     magic "NV2\\0"
    4    2     width
    6    2     height
    8    2     fps
    10   2     nframes
    12   4     pcm_bytes   (S16LE stereo @ 44100 -- what hda64 programs)
    16   4     frame_bytes (sum of all QOI blobs)
    20   12    reserved (zero)
    32   4*n   frame sizes, then n QOI blobs back to back, then the PCM.

QOI is the right codec here: the decoder is ~80 lines of C with no tables
(the spec is one page), and flat-gradient animation compresses to a few KiB
per frame -- which is what makes a 25-frame clip fit in the space budget.
The encoder below is the reference algorithm, not a shortcut: run / index /
diff / luma are all emitted, because RGB-only would triple the size.

usage: python3 tools/media/make_demo_media.py <out.nv2> [preview.ppm]
"""
import math
import os
import struct
import sys

W, H = 320, 180
FPS = 10
NFRAMES = 25
RATE = 44100
SECONDS = NFRAMES / float(FPS)          # 2.5 s of audio for 2.5 s of picture


# ---------------------------------------------------------------------
#  Frame synthesis (no PIL: plain byte work, rows built once per frame)
# ---------------------------------------------------------------------
def render(i):
    """One frame: a gradient backdrop, a travelling orb and a progress bar."""
    px = bytearray(W * H * 3)
    t = i / float(NFRAMES - 1) if NFRAMES > 1 else 0.0
    # Backdrop: a two-stop vertical gradient whose hue drifts with time, so
    # consecutive frames differ in the gradient but stay flat enough inside
    # each row that QOI's RUN opcode eats whole scanlines.
    top_r = int(12 + 40 * t)
    top_g = int(24 + 30 * t)
    top_b = int(56 + 70 * t)
    bot_r = int(70 + 60 * t)
    bot_g = int(20 + 20 * t)
    bot_b = int(110 + 40 * t)
    for y in range(H):
        f = y / float(H - 1)
        r = int(top_r + (bot_r - top_r) * f)
        g = int(top_g + (bot_g - top_g) * f)
        b = int(top_b + (bot_b - top_b) * f)
        px[y * W * 3:(y + 1) * W * 3] = bytes((r, g, b)) * W

    # Orb: filled circle, 30 px radius, sweeps left -> right.  Drawn with a
    # horizontal span per row so the interior is one long run per scanline.
    cx = int(30 + (W - 60) * t)
    cy = H // 2 + int(10 * math.sin(t * 6.283))
    rad = 30
    orb_r, orb_g, orb_b = 255, int(150 + 60 * t), 40
    for dy in range(-rad, rad + 1):
        y = cy + dy
        if y < 0 or y >= H:
            continue
        half = int(math.sqrt(max(0, rad * rad - dy * dy)))
        x0 = max(0, cx - half)
        x1 = min(W, cx + half + 1)
        if x1 > x0:
            px[(y * W + x0) * 3:(y * W + x1) * 3] = \
                bytes((orb_r, orb_g, orb_b)) * (x1 - x0)

    # Progress bar: 6 px tall at the bottom, filled up to t.
    bar_y = H - 14
    filled = int(W * t)
    px[bar_y * W * 3:(bar_y + 6) * W * 3] = \
        bytes((30, 34, 44)) * (6 * W)
    if filled > 0:
        for y in range(bar_y, bar_y + 6):
            px[(y * W) * 3:(y * W + filled) * 3] = bytes((90, 200, 255)) * filled
    return bytes(px)


# ---------------------------------------------------------------------
#  QOI encoder (reference algorithm: RUN / INDEX / DIFF / LUMA / RGB)
# ---------------------------------------------------------------------
def qoi_encode(pixels, w, h):
    out = bytearray(b"qoif")
    out += struct.pack(">IIBB", w, h, 3, 0)
    index = [(0, 0, 0, 0)] * 64
    prev_r = prev_g = prev_b = 0
    prev_a = 255
    run = 0
    n = w * h
    for i in range(n):
        p = i * 3
        r = pixels[p]
        g = pixels[p + 1]
        b = pixels[p + 2]
        if r == prev_r and g == prev_g and b == prev_b:
            run += 1
            if run == 62 or i == n - 1:
                out.append(0xC0 | (run - 1))
                run = 0
            continue
        if run > 0:
            out.append(0xC0 | (run - 1))
            run = 0
        hidx = (r * 3 + g * 5 + b * 7 + prev_a * 11) % 64
        if index[hidx] == (r, g, b, prev_a):
            out.append(hidx)
        else:
            index[hidx] = (r, g, b, prev_a)
            dr = r - prev_r
            dg = g - prev_g
            db = b - prev_b
            # Wrap to signed 8-bit, exactly as the spec's arithmetic does.
            dr = dr - 256 if dr > 127 else (dr + 256 if dr < -128 else dr)
            dg = dg - 256 if dg > 127 else (dg + 256 if dg < -128 else dg)
            db = db - 256 if db > 127 else (db + 256 if db < -128 else db)
            dr_dg = dr - dg
            db_dg = db - dg
            if -2 <= dr <= 1 and -2 <= dg <= 1 and -2 <= db <= 1:
                out.append(0x40 | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2))
            elif -32 <= dg <= 31 and -8 <= dr_dg <= 7 and -8 <= db_dg <= 7:
                out.append(0x80 | (dg + 32))
                out.append(((dr_dg + 8) << 4) | (db_dg + 8))
            else:
                out.append(0xFE)
                out.append(r)
                out.append(g)
                out.append(b)
        prev_r, prev_g, prev_b = r, g, b
    out += b"\x00" * 7 + b"\x01"
    return bytes(out)


# ---------------------------------------------------------------------
#  Audio: a two-tone chord with a soft envelope, S16LE stereo
# ---------------------------------------------------------------------
def pcm():
    nsamp = int(RATE * SECONDS)
    buf = bytearray(nsamp * 4)
    for i in range(nsamp):
        t = i / float(RATE)
        fade = min(1.0, t * 6.0) * min(1.0, (SECONDS - t) * 6.0)
        env = 0.5 * fade
        v = (math.sin(2 * math.pi * 440 * t) * 0.6 +
             math.sin(2 * math.pi * 660 * t) * 0.4)
        s = int(max(-1.0, min(1.0, v * env)) * 26000)
        struct.pack_into("<hh", buf, i * 4, s, s)
    return bytes(buf)


def main():
    out_path = sys.argv[1] if len(sys.argv) > 1 else "sfs_files/demo.nv2"
    preview = sys.argv[2] if len(sys.argv) > 2 else None

    frames = [qoi_encode(render(i), W, H) for i in range(NFRAMES)]
    audio = pcm()
    frame_bytes = sum(len(f) for f in frames)

    blob = bytearray()
    blob += b"NV2\x00"
    blob += struct.pack("<HHHHI I", W, H, FPS, NFRAMES,
                        len(audio), frame_bytes)
    blob += b"\x00" * 12
    for f in frames:
        blob += struct.pack("<I", len(f))
    for f in frames:
        blob += f
    blob += audio

    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "wb") as fh:
        fh.write(blob)

    print("wrote %s: %d bytes" % (out_path, len(blob)))
    print("  %dx%d @ %d fps, %d frames, %d bytes of QOI (%.1f KiB/frame)"
          % (W, H, FPS, NFRAMES, frame_bytes, frame_bytes / 1024.0 / NFRAMES))
    print("  pcm %d bytes (%.2f s @ %d Hz stereo)" % (len(audio), SECONDS, RATE))

    if preview:
        # First frame as a PPM, so a human can eyeball the picture without
        # booting anything (build/ artifacts are read by the reviewer).
        px = render(0)
        with open(preview, "wb") as fh:
            fh.write(b"P6\n%d %d\n255\n" % (W, H))
            fh.write(px)
        print("  preview %s" % preview)


if __name__ == "__main__":
    main()
