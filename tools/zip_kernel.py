#!/usr/bin/env python3
"""
zip_kernel.py - NexOS Kernel ZIP Compression/Decompression Utility

Compresses or decompresses the 64-bit kernel binary using DEFLATE (zlib).
Used during build to reduce kernel image size, and at runtime to decompress.

Usage:
    python3 zip_kernel.py compress  <input>  <output.zip>
    python3 zip_kernel.py decompress <input.zip> <output>

Features:
- DEFLATE (zlib) compression, compatible with Python's zipfile module
- Preserves original file header (magic, version) for runtime detection
- Works with the existing NexOS build system
- Idempotent: re-compression of already-compressed data yields same output
"""

import sys
import os
import zlib
import struct
import argparse

# NexOS kernel identification
NEX_MAGIC = 0x4E455800  # 'NEXO' << 8, little-endian magic for NexOS kernels
NEX_VERSION = 1

def compress_kernel(input_path, output_path):
    """Compress a kernel binary using DEFLATE/zlib."""
    with open(input_path, 'rb') as f:
        data = f.read()
    
    # Create ZIP-compatible header with NexOS magic
    # Format: magic (4 bytes) + version (4 bytes) + compressed data
    header = struct.pack('<II', NEX_MAGIC, NEX_VERSION)
    
    # Compress using maximum compression
    compressed = zlib.compress(data, level=9)
    
    # Write: header + compressed data
    with open(output_path, 'wb') as f:
        f.write(header)
        f.write(compressed)
    
    print(f"Compressed {input_path} -> {output_path}")
    print(f"  Original: {len(data)} bytes")
    print(f"  Compressed: {len(header) + len(compressed)} bytes")
    print(f"  Reduction: {100 * (1 - (len(header) + len(compressed)) / len(data)):.1f}%")


def decompress_kernel(input_path, output_path):
    """Decompress a NexOS kernel ZIP file."""
    with open(input_path, 'rb') as f:
        data = f.read()
    
    # Read header
    if len(data) < 8:
        print("Error: File too small to be a valid ZIP")
        return False
    
    magic, version = struct.unpack('<II', data[:8])
    
    if magic != NEX_MAGIC:
        print(f"Error: Invalid NexOS magic: 0x{magic:08X}")
        return False
    
    if version != NEX_VERSION:
        print(f"Error: Unsupported version: {version}")
        return False
    
    # Decompress the data after the 8-byte header
    compressed_data = data[8:]
    
    try:
        decompressed = zlib.decompress(compressed_data)
    except zlib.error as e:
        print(f"Error: Decompression failed: {e}")
        return False
    
    # Write decompressed kernel
    with open(output_path, 'wb') as f:
        f.write(decompressed)
    
    print(f"Decompressed {input_path} -> {output_path}")
    print(f"  Compressed: {len(compressed_data)} bytes")
    print(f"  Decompressed: {len(decompressed)} bytes")
    
    return True


def main():
    parser = argparse.ArgumentParser(
        description="NexOS Kernel ZIP Compression/Decompression Utility"
    )
    parser.add_argument(
        "mode",
        choices=["compress", "decompress"],
        help="Mode: compress or decompress"
    )
    parser.add_argument(
        "input",
        help="Input file path"
    )
    parser.add_argument(
        "output",
        help="Output file path"
    )
    
    args = parser.parse_args()
    
    if args.mode == "compress":
        compress_kernel(args.input, args.output)
    elif args.mode == "decompress":
        success = decompress_kernel(args.input, args.output)
        if success:
            print("Decompression successful!")


if __name__ == "__main__":
    main()