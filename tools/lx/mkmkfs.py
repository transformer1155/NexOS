#!/usr/bin/env python3
"""Build (or extend) the guest "share volume" and put files in it.

The 9p device in the VMM exports this volume's ROOT directory to the Linux
guest, which is how host files reach the guest without rebuilding the
initramfs.  The volume hangs off the primary IDE slave (0x1F0 / drive
0xB0) -- the two secondary channels already carry the guest kernel image
and the virtio-blk data disk.

Layout mirrors kernel64.cpp exactly: superblock at LBA 900, a 16-sector
entry table at 901, data from 917, 32-byte entries, root parent 0xFFFF.

    mkmkfs.py out.img file1 [file2 ...]        # one root entry per file
    mkmkfs.py --blank out.img                  # empty but valid volume

Existing images are extended in place, so calling it twice is fine.
"""
import os
import struct
import sys

SUPER_LBA = 900
TABLE_LBA = 901
TABLE_SECT = 16
DATA_LBA = 917
DATA_SECTORS = 15200
NAME_LEN = 20
ENTRY = 32
PER_SEC = 16
ROOT_PARENT = 0xFFFF
ENTRY_COUNT = TABLE_SECT * PER_SEC
VOL_SECTORS = DATA_LBA + DATA_SECTORS + 64
# 32-byte on-disk record, NOT sizeof(FileEntry): the kernel's struct is 36
# bytes because uint16 parent needs 2-byte alignment, so parent sits at
# offset 30 and the trailing "reserved" byte at 32 falls outside the slot.
# Packing with '<20sIIBHB' (parent at 29) makes every entry look like it
# belongs to some other parent and the export shows up empty.
ENTRY_FMT = '<20sIIBxH'
SIGNATURE = b'NX9PVOL1'   # LBA 0: lets the VMM log prove it reads this disk


def read_volume(path):
    if os.path.exists(path):
        return bytearray(open(path, 'rb').read())
    return bytearray(VOL_SECTORS * 512)


def get(vol, lba, n=512):
    off = lba * 512
    if off + n > len(vol):
        raise SystemExit("image too small for LBA %d" % lba)
    return vol[off:off + n]


def put(vol, lba, data):
    off = lba * 512
    if off + len(data) > len(vol):
        raise SystemExit("image too small for LBA %d" % lba)
    vol[off:off + len(data)] = data


def entries(vol):
    out = []
    for s in range(TABLE_SECT):
        sec = get(vol, TABLE_LBA + s)
        for e in range(PER_SEC):
            raw = sec[e * ENTRY:(e + 1) * ENTRY]
            name, size, start, typ, parent = struct.unpack(ENTRY_FMT, raw)
            out.append((name.split(b'\0')[0].decode('latin-1'), size, start,
                        typ, parent, s * PER_SEC + e))
    return out


def pack(name, size, start, typ, parent):
    return struct.pack(ENTRY_FMT, name.encode('latin-1')[:NAME_LEN - 1],
                       size, start, typ, parent)


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    blank = False
    if argv[1] == '--blank':
        blank = True
        argv = argv[:1] + argv[2:]
    path = argv[1]
    files = argv[2:]

    vol = read_volume(path)
    ents = entries(vol)

    free_lba = DATA_LBA
    for _, size, start, _, _, _ in ents:
        if start + (size + 511) // 512 > free_lba and start >= DATA_LBA:
            free_lba = start + (size + 511) // 512

    written = 0
    for f in files:
        data = open(f, 'rb').read()
        name = os.path.basename(f)[:NAME_LEN - 1]
        # Replace an existing entry of the same name rather than shadowing it.
        for nm, size, start, typ, parent, idx in ents:
            if nm == name and parent == ROOT_PARENT:
                sec = get(vol, TABLE_LBA + idx // PER_SEC)
                sec[(idx % PER_SEC) * ENTRY:(idx % PER_SEC + 1) * ENTRY] = b'\0' * ENTRY
                put(vol, TABLE_LBA + idx // PER_SEC, sec)
        slots = (len(data) + 511) // 512 or 1
        if free_lba + slots > DATA_LBA + DATA_SECTORS:
            raise SystemExit("FATAL: share volume data area full")
        start = free_lba
        for i in range(slots):
            chunk = data[i * 512:(i + 1) * 512]
            put(vol, start + i, chunk + b'\0' * (512 - len(chunk)))
        free_lba += slots
        ents = entries(vol)
        slot = next((e[5] for e in ents if e[0] == ''), None)
        if slot is None:
            raise SystemExit("FATAL: share volume table full")
        sec = get(vol, TABLE_LBA + slot // PER_SEC)
        sec[(slot % PER_SEC) * ENTRY:(slot % PER_SEC + 1) * ENTRY] = \
            pack(name, len(data), start, 0, ROOT_PARENT)
        put(vol, TABLE_LBA + slot // PER_SEC, sec)
        written += 1
        print("  %-16s %6d bytes @ LBA %d" % (name, len(data), start))

    live = [e for e in entries(vol) if e[0] != '']
    superblock = struct.pack('<4sHHIII', b'MKFS', 1, len(live), DATA_LBA,
                             free_lba, DATA_SECTORS)
    put(vol, SUPER_LBA, superblock + b'\0' * (512 - len(superblock)))
    put(vol, 0, SIGNATURE + b'\0' * (512 - len(SIGNATURE)))

    open(path, 'wb').write(bytes(vol))
    total = sum(1 for e in entries(vol) if e[0] and e[4] == ROOT_PARENT)
    print("share volume %s: %d root entries (%d added), free_lba=%d"
          % (path, total, written, free_lba))
    if blank and not files:
        print("blank volume: valid superblock, empty root")
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
