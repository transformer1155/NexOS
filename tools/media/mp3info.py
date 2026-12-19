#!/usr/bin/env python3
"""Minimal MP3 header walker: sample rate, channels, bitrate, frame count -> duration.

No ffmpeg, no third-party deps: parses MPEG-1/2/2.5 Layer III frame headers the
same way the decoder will, so it also validates that the file really is a
plain MP3 stream (and shows any ID3v2 tag size, which is the usual reason a
naive "start decoding at byte 0" driver hears silence).
"""
import sys

BR = {  # (version_is_mpeg1, layer3) bitrate table index -> kbps
    1: [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0],
    2: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
}
SR = {3: [44100, 48000, 32000], 2: [22050, 24000, 16000], 0: [11025, 12000, 8000]}

data = open(sys.argv[1], 'rb').read()
n = len(data)
off = 0
if data[:3] == b'ID3':
    size = (data[6] << 21) | (data[7] << 14) | (data[8] << 7) | data[9]
    print(f"ID3v2.{data[3]} tag: {size} bytes (+10 header) -> audio starts at {size + 10}")
    off = size + 10

frames = 0
first = None
total_bytes = 0
samples = 0
while off + 4 <= n:
    h = data[off:off + 4]
    if h[0] != 0xFF or (h[1] & 0xE0) != 0xE0:
        off += 1
        continue
    ver = (h[1] >> 3) & 0x03      # 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5
    layer = (h[1] >> 1) & 0x03    # 1 = Layer III
    br_i = (h[2] >> 4) & 0x0F
    sr_i = (h[2] >> 2) & 0x03
    pad = (h[2] >> 1) & 0x01
    ch = (h[3] >> 6) & 0x03       # 3 = mono, else stereo/joint
    if layer != 1 or ver == 1 or sr_i == 3 or br_i in (0, 15):
        off += 1
        continue
    mpeg1 = (ver == 3)
    sr = SR[ver][sr_i]
    kbps = BR[1 if mpeg1 else 2][br_i]
    if mpeg1:
        spf = 1152
        flen = int(144000 * kbps / sr) + pad
    else:
        spf = 576
        flen = int(72000 * kbps / sr) + pad
    if first is None:
        first = dict(ver=ver, sr=sr, ch=ch, kbps=kbps, spf=spf, flen=flen)
    frames += 1
    samples += spf
    total_bytes += flen
    off += flen

print(f"frames={frames} samples={samples} duration={samples / first['sr']:.2f}s "
      f"audio_bytes={total_bytes}")
print(f"sample_rate={first['sr']} channels={'mono' if first['ch'] == 3 else 'stereo'} "
      f"bitrate={first['kbps']}kbps spf={first['spf']} first_frame_len={first['flen']}")
print(f"pcm_estimate={samples * 2 * (1 if first['ch'] == 3 else 2)} bytes")
