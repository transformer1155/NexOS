#!/usr/bin/env python3
# Emit the 8-byte "NXB2" window-size trailer for a ring-3 payload blob.
#
# The flat blob (objcopy -O binary) contains only the file-backed LOAD
# bytes; .bss is filesz==0 in the ELF and is DROPPED.  The resident
# scheduler (user64_res_map) must nevertheless map and zero-fill the
# BSS, and it cannot know how much of it exists without help.  The build
# appends this trailer: magic u32 0x3242584E ("NXB2" little-endian) and
# u32 window_bytes = highest (VirtAddr + MemSiz) over all LOAD segments,
# relative to the user base 0x8000000000, rounded up to a page.
#
# usage: payload_pages.py <payload.elf> > trailer.bin   (append to blob)
import struct
import subprocess
import sys

BASE = 0x8000000000
WIN_MAX = 0x1FF000  # user window minus the stack page

elf = sys.argv[1]
out = subprocess.run(["readelf", "-lW", elf], capture_output=True,
                     text=True, check=True).stdout

top = 0
for line in out.splitlines():
    f = line.split()
    if len(f) >= 7 and f[0] == "LOAD":
        vaddr = int(f[2], 16)
        memsz = int(f[5], 16)
        top = max(top, vaddr + memsz)

win = max(0, top - BASE)
win = (win + 4095) // 4096 * 4096
if win > WIN_MAX:
    win = WIN_MAX
sys.stdout.buffer.write(struct.pack("<II", 0x3242584E, win))
