#!/usr/bin/env python3
"""Assemble the guest disk: bzImage | LXR1 initrd block | optional LXC1 keys.

  mkdisk.py <kernel> <initramfs.cpio> <out.img> [commands-file]

Without a commands file the LXC1 block is written with length 0: the VMM
still enables the virtual-keyboard port (so /init goes interactive) but no
keystroke is pre-typed -- everything must come from the live 0x640 UART.
"""
import os
import struct
import sys

INITRD_LBA = 32768

kernel, initrd, out = sys.argv[1], sys.argv[2], sys.argv[3]
cmds = b""
if len(sys.argv) > 4 and sys.argv[4] != "-":
    with open(sys.argv[4], "rb") as f:
        cmds = f.read()

img = bytearray(open(kernel, "rb").read())
size = os.path.getsize(initrd)
off = INITRD_LBA * 512
if len(img) > off:
    raise SystemExit("kernel bigger than the reserved %d bytes" % off)
img += b"\0" * (off - len(img))
if len(cmds) > 504:
    raise SystemExit("LXC1 command block too large (%d > 504)" % len(cmds))

hdr = b"LXR1" + struct.pack("<I", size) + b"\0" * 504
kb = b"LXC1" + struct.pack("<I", len(cmds)) + cmds
kb += b"\0" * (512 - len(kb))
pad = (-size) % 512
with open(out, "wb") as f:
    f.write(bytes(img))
    f.write(hdr)
    f.write(open(initrd, "rb").read())
    f.write(b"\0" * pad)
    f.write(kb)
    f.write(b"\0" * 512)
print("guest disk: %d bytes (kernel %d, initrd %d+%d pad, LXC1 %d bytes)" %
      (os.path.getsize(out), len(img), size, pad, len(cmds)))
