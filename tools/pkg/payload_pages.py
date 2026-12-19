#!/usr/bin/env python3
# Emit the 12-byte "NXB2" window trailer for a ring-3 payload blob.
#
# The flat blob (objcopy -O binary) contains only the file-backed LOAD
# bytes; .bss is filesz==0 in the ELF and is DROPPED.  The resident
# scheduler (user64_res_map) must nevertheless map and zero-fill the
# BSS, and it cannot know how much of it exists without help.  The build
# appends this trailer:
#
#   legacy  (8 B) : magic u32 | window_bytes u32
#   current (12 B): magic u32 | window_bytes u32 | code_bytes u32
#
#   magic       u32 0x3242584E ("NXB2" little-endian)
#   window_bytes u32  highest (VirtAddr + MemSiz) over all LOAD segments,
#                     relative to the user base 0x8000000000, page-rounded
#   code_bytes  u32   highest (VirtAddr + Size) over SHF_EXECINSTR
#                     PROGBITS sections, relative to the base, NOT rounded
#
# Why code_bytes: the kernel's W^X policy maps blob FILE pages RX and
# the zero-filled tail (.bss/heap) RW+NX.  With only the file size to go
# on, .data lives in an RX page and any payload that writes a file-backed
# global dies with #PF err=7 (observed: hello_win, rc=0xF00E at
# cr2=0x80000002EC0).  code_bytes tells the loader where executable
# sections end: pages below it stay RX, everything above (.rodata tail,
# .data, .bss window) becomes RW+NX.
#
# Safety gate: a writable PROGBITS section that shares a page with the
# code tail would stay read-only (that page is RX).  We require every
# writable section to start at or beyond the RX page boundary and fail
# the build otherwise -- fix the layout, never ship a payload that
# faults on its first global store.
#
# usage: payload_pages.py <payload.elf> > trailer.bin   (append to blob)
import struct
import subprocess
import sys

BASE = 0x8000000000
WIN_MAX = 0x1FF000  # user window minus the stack page
PAGE = 4096

elf = sys.argv[1]

seg = subprocess.run(["readelf", "-lW", elf], capture_output=True,
                     text=True, check=True).stdout
top = 0
for line in seg.splitlines():
    f = line.split()
    if len(f) >= 7 and f[0] == "LOAD":
        vaddr = int(f[2], 16)
        memsz = int(f[5], 16)
        top = max(top, vaddr + memsz)

win = max(0, top - BASE)
win = (win + PAGE - 1) // PAGE * PAGE
if win > WIN_MAX:
    win = WIN_MAX

sec = subprocess.run(["readelf", "-SW", elf], capture_output=True,
                     text=True, check=True).stdout
code_end = 0          # highest byte covered by an executable section
write_starts = []     # (name, addr) of writable PROGBITS sections
for line in sec.splitlines():
    stripped = line.strip()
    if not stripped.startswith("["):
        continue
    f = stripped.split()
    # [ Nr] name type address off size es flags ...
    if len(f) < 9 or f[2] == "NULL" or f[3] != "PROGBITS":
        continue
    try:
        addr = int(f[4], 16)
        size = int(f[6], 16)
    except ValueError:
        continue
    flags = f[8]
    if "X" in flags:
        code_end = max(code_end, addr + size)
    if "W" in flags and size > 0:
        write_starts.append((f[2], addr))

code_bytes = max(0, code_end - BASE)
if code_bytes == 0:
    # no executable section info -> be conservative, whole file is code
    # (legacy behaviour; the kernel then maps file pages RX)
    code_bytes = win
rx_pages = (code_bytes + PAGE - 1) // PAGE
rx_limit = rx_pages * PAGE

for name, addr in write_starts:
    off = addr - BASE
    if 0 <= off < rx_limit:
        sys.stderr.write(
            "payload_pages: ERROR: writable section %s at +%#x shares a "
            "page with code (RX pages cover +%#x); .data would be "
            "read-only and the payload would #PF on its first global "
            "store. Page-align .data in the payload's link script.\n"
            % (name, off, rx_limit))
        sys.exit(1)

sys.stdout.buffer.write(struct.pack("<III", 0x3242584E, win, code_bytes))
