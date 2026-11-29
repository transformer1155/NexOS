#!/usr/bin/env python3
"""Build the guest initramfs: a newc cpio containing /init (and /bin/hello).

The format is the one Linux's initramfs unpacker documents in
Documentation/driver-api/early-userspace/buffer-format.rst: a sequence of
"newc" entries, each  6-byte magic + thirteen 8-char hex fields + NUL
terminated name (4-byte aligned) + data (4-byte aligned), ending with an
entry named TRAILER!!!.

Usage: mk_initramfs.py <init-elf> <out.cpio> [extra-elf:name ...]
       e.g. mk_initramfs.py build/lx/init out.cpio build/lx/hello:/bin/hello
"""
import os
import stat
import sys

MAGIC = b"070701"


def _hdr(name: bytes, ino: int, mode: int, size: int) -> bytes:
    fields = [
        ino, mode, 0, 0, 1, 0, size, 0, 0, 0, 0, len(name) + 1, 0
    ]
    out = MAGIC + b"".join(b"%08X" % f for f in fields) + name + b"\0"
    pad = (-len(out)) % 4
    return out + b"\0" * pad


def build(init_path: str, out_path: str, extras: list) -> int:
    mode = stat.S_IFREG | 0o755
    dirmode = stat.S_IFDIR | 0o755
    blob = bytearray()
    ino = 1
    entries = [("init", open(init_path, "rb").read())]
    dirs = []
    for spec in extras:
        if ":" not in spec:
            raise SystemExit("extra must be <file>:<name-in-cpio>, got %r" % spec)
        path, name = spec.split(":", 1)
        name = name.lstrip("/")
        entries.append((name, open(path, "rb").read()))
        # The initramfs unpacker does NOT create intermediate directories:
        # /bin/hello needs an explicit bin/ entry or the file silently
        # never lands and execve fails with exit code 127.
        # ...and neither does it create *nested* ones, so every prefix of
        # the path has to be an explicit directory entry (lib/,
        # lib/modules/, lib/modules/7.2.15+kali-amd64/, ...).
        parts = name.split("/")[:-1]
        for k in range(1, len(parts) + 1):
            d = "/".join(parts[:k])
            if d and d not in dirs:
                dirs.append(d)
    for d in dirs:
        blob += _hdr(d.encode(), ino, dirmode, 0)
        ino += 1
    for name, data in entries:
        blob += _hdr(name.encode(), ino, mode, len(data))
        ino += 1
        blob += data
        blob += b"\0" * ((-len(data)) % 4)
    blob += _hdr(b"TRAILER!!!", 0, 0, 0)
    with open(out_path, "wb") as f:
        f.write(blob)
    print("initramfs: %s -> %s (%d bytes; %s)" % (
        init_path, out_path, len(blob),
        ", ".join("%s=%dB" % (n, len(d)) for n, d in entries)))
    return 0


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    sys.exit(build(sys.argv[1], sys.argv[2], sys.argv[3:]))
