#!/usr/bin/env python3
"""
make_vol_disk.py - build the NexOS user-data disk that the file manager
shows as TWO volumes.

WHY THIS EXISTS
---------------
The file manager (M-062) lists every volume it can reach:

    SFS    the system volume inside the boot image   (read-only)
    MKFS   this disk's raw MKFS area at LBA 900      (read-write)
    FAT32  a FAT partition on this disk              (read-only)

SFS always exists (it is part of os_v2.img).  The other two need a second
ATA disk, which nothing in the default single-disk image provides -- so
`mkfs.init()` reports "not mounted" and the file manager can only show the
system volume.  This tool produces that second disk, pre-formatted, with a
little sample content so the "copy between volumes" paths are visible on a
fresh boot instead of on an empty list.

LAYOUT (deliberately mirrors tools/make_data_disk.py)
-----------------------------------------------------
    LBA 0            MBR, one active partition (type 0x0C = FAT32 LBA)
    LBA 900          MKFS superblock  (magic "MKFS", version 2)
    LBA 901..916     MKFS file table  (16 sectors x 16 entries = 256)
    LBA 917..16116   MKFS data area   (15200 sectors = 7.4 MiB)
    LBA 20480..      FAT32 partition  (mkfs.vfat + mcopy)

The MKFS area is untouched by the FAT partition: 16116 < 20480, so the two
filesystems never share a sector.  That is the one invariant worth keeping
when the sizes in this file change.

Usage (the FAT steps need dosfstools + mtools, i.e. run it in WSL):
    python3 tools/make_vol_disk.py --out build/data_vol.raw
    python3 tools/make_vol_disk.py --out build/data_vol.raw --fat-mb 24
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

SECTOR = 512

MKFS_SUPER_LBA = 900
MKFS_TABLE_LBA = 901
MKFS_TABLE_SECT = 16
MKFS_DATA_LBA = 917
MKFS_DATA_SECTORS = 15200
MKFS_VERSION = 2

FAT_START_LBA = 20480
FAT_TYPE = 0x0C                 # FAT32 LBA

NAME_LEN = 20
ENTRY_SIZE = 32
ENTRY_PER_SEC = 16
DIR_SECT = 16
TYPE_FILE = 0
TYPE_DIR = 1
ROOT = 0xFFFF


class MkfsBuilder:
    """Tiny MKFS writer: flat index space, parent pointers, sector allocator."""

    def __init__(self, disk):
        self.disk = disk                 # bytearray of the whole image
        self.free_lba = MKFS_DATA_LBA
        self.entries = []                # (name, size, start_lba, type, parent)

    def _dir_index(self, parent_idx):
        """Index of the parent directory, or ROOT."""
        return ROOT if parent_idx is None else parent_idx

    def add(self, name, data=b"", parent=None):
        nb = name.encode("utf-8")
        assert len(nb) < NAME_LEN, (name, len(nb))
        parent_idx = self._dir_index(parent)
        idx = len(self.entries)
        start = self.free_lba
        sectors = max(1, (len(data) + SECTOR - 1) // SECTOR)
        assert self.free_lba + sectors <= MKFS_DATA_LBA + MKFS_DATA_SECTORS, "MKFS full"
        off = start * SECTOR
        self.disk[off:off + len(data)] = data
        self.free_lba += sectors
        self.entries.append({
            "name": name, "size": len(data), "start": start,
            "type": TYPE_FILE, "parent": parent_idx,
        })
        return idx

    def mkdir(self, name, parent=None):
        idx = len(self.entries)
        self.entries.append({
            "name": name, "size": 0, "start": 0,
            "type": TYPE_DIR, "parent": self._dir_index(parent),
        })
        return idx

    def flush(self):
        sb = struct.pack("<4sHHIII", b"MKFS", MKFS_VERSION,
                         len(self.entries), MKFS_DATA_LBA,
                         self.free_lba, MKFS_DATA_SECTORS)
        self.disk[MKFS_SUPER_LBA * SECTOR:
                  MKFS_SUPER_LBA * SECTOR + len(sb)] = sb

        table = bytearray(MKFS_TABLE_SECT * SECTOR)
        for i, e in enumerate(self.entries):
            if i >= MKFS_TABLE_SECT * ENTRY_PER_SEC:
                raise SystemExit("MKFS table overflow (max 256 entries)")
            rec = struct.pack("<20sIIBHB", e["name"].encode("utf-8"),
                              e["size"], e["start"], e["type"],
                              e["parent"], 0)
            table[i * ENTRY_SIZE:(i + 1) * ENTRY_SIZE] = rec
        base = MKFS_TABLE_LBA * SECTOR
        self.disk[base:base + len(table)] = table


def build_mbr(total_sectors):
    mbr = bytearray(SECTOR)
    # partition entry at 446: boot, chs, type, chs, start_lba, sectors
    struct.pack_into("<B3sB3sII", mbr, 446,
                     0x80, b"\x00\x00\x00", FAT_TYPE, b"\x00\x00\x00",
                     FAT_START_LBA, total_sectors - FAT_START_LBA)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    return bytes(mbr)


def make_fat(path, size_mb, media_files=()):
    """Format a FAT32 filesystem image and drop a few sample files in it.

    media_files: (host_path, volume_name) pairs copied into the FAT root.
    This is how a song reaches the media player: the compressed file lives
    on the data disk, never inside os_v2.img (the SFS cannot grow -- the
    Linux partition follows it and the disk ends right after it)."""
    with open(path, "wb") as f:
        f.truncate(size_mb * 1024 * 1024)
    try:
        subprocess.run(["mkfs.vfat", "-F", "32", "-n", "NEXOS", path],
                       check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.STDOUT)
    except (OSError, subprocess.CalledProcessError) as exc:
        print("WARNING: mkfs.vfat unusable (%s); FAT32 volume stays unmounted"
              % exc, file=sys.stderr)
        return False

    samples = {
        "README.TXT": b"NexOS FAT32 volume\r\n"
                      b"This partition lives on the data disk and is mounted\r\n"
                      b"read-only by the file manager (M-062).\r\n",
        "NOTES.TXT": b"Drag a file from MKFS onto the FAT32 tile: the copy\r\n"
                     b"is refused and the status line says why.\r\n",
        "PHOTO.BMP": bytes(range(256)) * 24,
    }
    ok = True
    try:
        for name, blob in samples.items():
            with tempfile.NamedTemporaryFile(suffix=os.path.splitext(name)[1],
                                             delete=False) as tf:
                tf.write(blob)
                src = tf.name
            try:
                subprocess.run(["mcopy", "-i", path, src, "::" + name],
                               check=True, stdout=subprocess.DEVNULL,
                               stderr=subprocess.STDOUT)
            except (OSError, subprocess.CalledProcessError) as exc:
                print("WARNING: mcopy %s failed (%s)" % (name, exc),
                      file=sys.stderr)
                ok = False
            finally:
                os.remove(src)

        for host_path, vol_name in media_files:
            try:
                subprocess.run(["mcopy", "-i", path, host_path, "::" + vol_name],
                               check=True, stdout=subprocess.DEVNULL,
                               stderr=subprocess.STDOUT)
                print("  FAT32 media: %s -> %s" % (host_path, vol_name))
            except (OSError, subprocess.CalledProcessError) as exc:
                print("WARNING: mcopy %s failed (%s)" % (host_path, exc),
                      file=sys.stderr)
                ok = False
    finally:
        pass
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="build/data_vol.raw")
    ap.add_argument("--fat-mb", type=int, default=24,
                    help="size of the FAT32 partition (default 24 MiB)")
    ap.add_argument("--no-fat", action="store_true",
                    help="skip the FAT partition (MKFS only)")
    ap.add_argument("--media-dir", default="tools/media/local",
                    help="directory whose *.mp3 files are copied to the "
                         "FAT32 root for the media player (default "
                         "tools/media/local; missing dir = repo sample only)")
    args = ap.parse_args()

    # The user's own songs (gitignored) first, then the repo-owned sample so
    # a fresh checkout still has something to play.
    media = []
    mdir = args.media_dir
    if os.path.isdir(mdir):
        for fn in sorted(os.listdir(mdir)):
            if fn.lower().endswith(".mp3"):
                media.append((os.path.join(mdir, fn), fn))
    repo_sample = "tools/media/sample.mp3"
    if os.path.exists(repo_sample):
        media.append((repo_sample, "sample.mp3"))

    fat_sectors = args.fat_mb * 1024 * 1024 // SECTOR
    total = FAT_START_LBA + fat_sectors
    disk = bytearray(total * SECTOR)

    # ---- MKFS content: enough to exercise open / copy / rename ----------
    b = MkfsBuilder(disk)
    docs = b.mkdir("文档")
    pics = b.mkdir("图片")
    b.add("欢迎.txt",
          "欢迎使用 NexOS 文件管理器。\r\n"
          "选中文件按 O 可以编辑，右键菜单里有全部操作。\r\n"
          "把文件拖到右侧另一个卷上就能复制过去。\r\n".encode("utf-8"))
    b.add("说明.txt",
          "这个卷是 MKFS 数据盘，可以新建、重命名、删除文件。\r\n".encode("utf-8"))
    b.add("清单.txt", b"1. item one\r\n2. item two\r\n3. item three\r\n", parent=docs)
    b.add("笔记.txt", b"Editable from the file manager: type, then Ctrl+S.\r\n",
          parent=docs)
    b.add("示例.bin", bytes(range(64)) * 8, parent=pics)
    b.flush()
    assert b.free_lba <= MKFS_DATA_LBA + MKFS_DATA_SECTORS

    # ---- FAT32 partition ------------------------------------------------
    fat_ok = False
    if not args.no_fat:
        with tempfile.NamedTemporaryFile(suffix=".fat", delete=False) as tf:
            fat_path = tf.name
        try:
            fat_ok = make_fat(fat_path, args.fat_mb, media)
            if fat_ok:
                with open(fat_path, "rb") as f:
                    blob = f.read()
                off = FAT_START_LBA * SECTOR
                disk[off:off + len(blob)] = blob[:len(disk) - off]
        finally:
            try:
                os.remove(fat_path)
            except OSError:
                pass

    disk[0:SECTOR] = build_mbr(total)

    with open(args.out, "wb") as f:
        f.write(disk)

    print("wrote %s: %d sectors (%.1f MiB)"
          % (args.out, total, total * SECTOR / 1048576.0))
    print("  MKFS  entries=%d  free_lba=%d  data=[%d..%d]"
          % (len(b.entries), b.free_lba, MKFS_DATA_LBA,
             MKFS_DATA_LBA + MKFS_DATA_SECTORS - 1))
    print("  FAT32 partition at LBA %d (%d MiB)%s"
          % (FAT_START_LBA, args.fat_mb,
             "" if fat_ok else "  [UNFORMATTED: no mkfs.vfat]"))


if __name__ == "__main__":
    main()
