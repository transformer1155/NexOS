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
import zlib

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

# One sector after LXC1 is the LXBLK01 descriptor.  By default it stays
# zeroed, so the VMM falls back to the legacy whole-disk behaviour.  Set
# LXBLK_SECTORS (and optionally LXBLK_START_LBA / IO_BASE / DRIVE / FLAGS)
# to export a fixed LBA window on a NexOS-managed ATA disk.
cfg = bytearray(512)
if os.environ.get("LXBLK_SECTORS"):
    def env_int(name, default):
        return int(os.environ.get(name, str(default)), 0)

    cfg[0:8] = b"LXBLK01\0"
    struct.pack_into("<I", cfg, 8, 1)                 # version
    struct.pack_into("<I", cfg, 12, 512)              # bytes
    struct.pack_into("<Q", cfg, 16, env_int("LXBLK_START_LBA", 0))
    struct.pack_into("<Q", cfg, 24, env_int("LXBLK_SECTORS", 0))
    struct.pack_into("<H", cfg, 32, env_int("LXBLK_IO_BASE", 0x170))
    struct.pack_into("<B", cfg, 34, env_int("LXBLK_DRIVE", 0xF0))
    struct.pack_into("<B", cfg, 35, env_int("LXBLK_FLAGS", 0))
    # CRC covers the other 511 bytes; the crc field is zero while computing.
    struct.pack_into("<I", cfg, 36, 0)
    struct.pack_into("<I", cfg, 36, zlib.crc32(bytes(cfg)) & 0xffffffff)

with open(out, "wb") as f:
    f.write(bytes(img))
    f.write(hdr)
    f.write(open(initrd, "rb").read())
    f.write(b"\0" * pad)
    f.write(kb)
    f.write(cfg)
print("guest disk: %d bytes (kernel %d, initrd %d+%d pad, LXC1 %d bytes, LXBLK01 %s)" %
      (os.path.getsize(out), len(img), size, pad, len(cmds),
       "yes" if os.environ.get("LXBLK_SECTORS") else "no"))
