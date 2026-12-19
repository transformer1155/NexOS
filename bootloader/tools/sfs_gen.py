#!/usr/bin/env python3
"""
sfs_gen.py - Simple File System (SFS) image generator

Creates a binary SFS image from files in a source directory.
The image is written to the BIOS disk at LBA 800 during build.

SFS layout:
  Sector 0 (LBA 800):  Superblock
    magic[4] = "SFS\0"
    version  = 1 (uint16)
    file_count (uint16)
    data_start (uint32) = 817
    free_lba   (uint32)
    total_sectors (uint32)
    free_map_sectors (uint16) = 1

  Sector 1 (LBA 801): Free sector bitmap (512 bytes = 4096 bits)
    1 bit per data sector; 1 = free, 0 = used

  Sectors 2-17 (LBA 802-817): Directory
    16 entries per sector, 32 bytes each = 256 max entries
    Each entry: name[20] + size(4) + start_lba(4) + type(1) + parent(2) + reserved(1)

  Sectors 18+ (LBA 818+): File data (each file padded to sector boundary)
"""
import sys, os, struct

def main():
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument('source_dir')
    parser.add_argument('output_img')
    parser.add_argument('--exclude-fonts', action='store_true')
    parser.add_argument('--exclude-tex', action='store_true')
    args = parser.parse_args()

    src_dir = args.source_dir
    out_img = args.output_img

    # Collect files from source directory
    files = []
    if os.path.isdir(src_dir):
        for name in sorted(os.listdir(src_dir)):
            fpath = os.path.join(src_dir, name)
            if os.path.isfile(fpath):
                if args.exclude_fonts and name.endswith(('.hex', '.bdf', '.pcf', '.zfont')):
                    continue
                if args.exclude_tex and name.startswith('tex_'):
                    continue
                data = open(fpath, 'rb').read()
                if len(name) >= 20:
                    print(f"Warning: filename '{name}' too long, truncating")
                    name = name[:19]
                files.append((name, data))

    print(f"SFS: packing {len(files)} files from {src_dir}")

    # Build the image
    SECTOR = 512
    ENTRY_SIZE = 32
    ENTRIES_PER_SECTOR = SECTOR // ENTRY_SIZE  # 16
    DIR_SECTORS = 16
    # New layout: LBA 800 superblock, LBA 801 free bitmap, LBA 802-817 directory (16 sectors), LBA 818+ data
    BITMAP_LBA = 1
    DIR_START_LBA = 2
    DATA_START_LBA = DIR_START_LBA + DIR_SECTORS  # 18

    # Calculate file layout
    entries = []
    current_lba = DATA_START_LBA
    file_data = b''
    total_data_sectors = 0

    for name, data in files:
        size = len(data)
        sectors = (size + SECTOR - 1) // SECTOR
        if sectors == 0:
            sectors = 1
        # Pad data to sector boundary
        padded = data + b'\x00' * (sectors * SECTOR - size)
        # Store relative sector (relative to DATA_START_LBA)
        entries.append((name, size, current_lba - DATA_START_LBA))
        file_data += padded
        current_lba += sectors
        total_data_sectors += sectors
        print(f"  {name}: {size} bytes -> LBA {current_lba - sectors} ({sectors} sectors)")

    # Build superblock (512 bytes)
    sb = bytearray(SECTOR)
    sb[0:4] = b'SFS\x00'
    struct.pack_into('<H', sb, 4, 1)          # version
    struct.pack_into('<H', sb, 6, len(files))  # file_count
    struct.pack_into('<I', sb, 8, DATA_START_LBA)  # data_start
    struct.pack_into('<I', sb, 12, current_lba)    # free_lba (next free data LBA)
    struct.pack_into('<I', sb, 16, 207)            # total_sectors (max volume size)
    struct.pack_into('<H', sb, 20, 1)              # free_map_sectors

    # Build free bitmap (512 bytes = 4096 bits)
    # 1 = free, 0 = used
    # Mark all sectors as free initially, then mark used ones
    free_map = bytearray(SECTOR)
    # Mark all 4096 bits as free (1)
    for i in range(SECTOR):
        free_map[i] = 0xFF
    # Mark used data sectors (the ones we allocated)
    for name, size, rel_lba in entries:
        sectors = (size + SECTOR - 1) // SECTOR
        if sectors == 0:
            sectors = 1
        for i in range(sectors):
            sector_idx = rel_lba + i
            if sector_idx < 4096:
                byte_idx = sector_idx // 8
                bit_idx = sector_idx % 8
                free_map[byte_idx] &= ~(1 << bit_idx)

    # Build directory (16 sectors = 8192 bytes)
    directory = bytearray(DIR_SECTORS * SECTOR)
    for i, (name, size, rel_lba) in enumerate(entries):
        offset = i * ENTRY_SIZE
        name_bytes = name.encode('ascii')[:19]
        directory[offset:offset + len(name_bytes)] = name_bytes
        directory[offset + len(name_bytes)] = 0  # null terminator
        struct.pack_into('<I', directory, offset + 20, size)       # size at offset 20
        struct.pack_into('<I', directory, offset + 24, rel_lba)    # start_lba (relative) at offset 24
        directory[offset + 28] = 0                                  # type = file (0)
        struct.pack_into('<H', directory, offset + 29, 0xFFFF)     # parent = root (0xFFFF)
        directory[offset + 31] = 0                                  # reserved

    # Write the complete image
    with open(out_img, 'wb') as f:
        f.write(sb)                    # LBA 800
        f.write(free_map)              # LBA 801
        f.write(directory)             # LBA 802-817
        f.write(file_data)             # LBA 818+

    total_size = len(sb) + len(free_map) + len(directory) + len(file_data)
    total_sectors = (total_size + SECTOR - 1) // SECTOR
    print(f"SFS image: {out_img} ({total_size} bytes, {total_sectors} sectors)")
    print(f"  Superblock:  LBA 800")
    print(f"  Free bitmap: LBA 801")
    print(f"  Directory:   LBA 802-817")
    print(f"  Data:        LBA {DATA_START_LBA}-{current_lba - 1}")

if __name__ == '__main__':
    main()
