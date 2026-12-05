#!/usr/bin/env python3
"""
pkg_pack.py - Creates .nxpkg package files from staging directory

Usage: pkg_pack.py <staging_dir> <output.nxpkg> [--sign key.pem]
"""

import sys
import os
import json
import struct
import hashlib
import zlib
import base64
import argparse
from pathlib import Path

# Package format constants
PKG_MAGIC = b'NEXPKG\0'
PKG_VERSION = 2

class PackageBuilder:
    def __init__(self, staging_dir):
        self.staging_dir = Path(staging_dir)
        self.manifest = None
        self.files = []  # list of (rel_path, abs_path, size, crc32)
        self.data_offset = 0

    def load_manifest(self):
        manifest_path = self.staging_dir / 'manifest.json'
        if not manifest_path.exists():
            raise FileNotFoundError(f'manifest.json not found in {self.staging_dir}')
        with open(manifest_path, 'r') as f:
            self.manifest = json.load(f)
        return self.manifest

    def scan_files(self):
        """Scan staging directory for files to include"""
        if not self.manifest:
            self.load_manifest()

        # Files to always include
        include_patterns = [
            'app.mex',
            'manifest.json',
            'resources/**/*',
            'native/**/*',
            'scripts/**/*',
        ]

        for pattern in include_patterns:
            for path in self.staging_dir.glob(pattern):
                if path.is_file():
                    rel = path.relative_to(self.staging_dir)
                    # Skip manifest.json (handled separately)
                    if str(rel) == 'manifest.json':
                        continue
                    with open(path, 'rb') as f:
                        data = f.read()
                    crc = zlib.crc32(data) & 0xFFFFFFFF
                    self.files.append({
                        'name': str(rel).replace('\\', '/'),
                        'path': path,
                        'size': len(data),
                        'crc32': crc,
                    })

        # Sort for deterministic output
        self.files.sort(key=lambda f: f['name'])

    def build(self, output_path, sign_key=None):
        """Build the .nxpkg file"""
        self.load_manifest()
        self.scan_files()

        # Serialize manifest
        manifest_json = json.dumps(self.manifest, separators=(',', ':')).encode('utf-8')

        # Build file table
        file_table = bytearray()
        for f in self.files:
            name = f['name'].encode('utf-8')
            if len(name) > 255:
                raise ValueError(f'File name too long: {f["name"]}')
            file_table.extend(struct.pack('<B', len(name)))
            file_table.extend(name)
            file_table.extend(struct.pack('<III', f['size'], f['offset'], f['crc32']))

        # Calculate offsets
        header_size = 64
        manifest_offset = header_size
        manifest_size = len(manifest_json)
        file_table_offset = manifest_offset + manifest_size
        file_table_size = len(file_table)
        data_offset = file_table_offset + file_table_size

        # Update file offsets
        current_offset = data_offset
        for f in self.files:
            f['offset'] = current_offset
            current_offset += f['size']

        # Rebuild file table with correct offsets
        file_table = bytearray()
        for f in self.files:
            name = f['name'].encode('utf-8')
            file_table.extend(struct.pack('<B', len(name)))
            file_table.extend(name)
            file_table.extend(struct.pack('<III', f['size'], f['offset'], f['crc32']))

        file_table_size = len(file_table)
        data_offset = file_table_offset + file_table_size
        current_offset = data_offset
        for f in self.files:
            f['offset'] = current_offset
            current_offset += f['size']

        # Write package
        with open(output_path, 'wb') as out:
            # Header
            out.write(PKG_MAGIC)
            out.write(struct.pack('<I', PKG_VERSION))
            out.write(struct.pack('<IIIIIII',
                manifest_offset, manifest_size,
                file_table_offset, file_table_size,
                data_offset, 0, 0))  # flags, reserved
            out.write(b'\x00' * 24)  # reserved

            # Manifest
            out.write(manifest_json)
            if out.tell() != file_table_offset:
                # Pad if needed
                out.write(b'\x00' * (file_table_offset - out.tell()))

            # File table
            out.write(file_table)
            if out.tell() != data_offset:
                out.write(b'\x00' * (data_offset - out.tell()))

            # File data
            for f in self.files:
                with open(f['path'], 'rb') as fp:
                    data = fp.read()
                if len(data) != f['size']:
                    raise ValueError(f'File size changed during pack: {f["name"]}')
                crc = zlib.crc32(data) & 0xFFFFFFFF
                if crc != f['crc32']:
                    raise ValueError(f'CRC mismatch for {f["name"]}')
                out.write(data)

            # Signature placeholder (at end of file for now)
            if sign_key:
                self._sign_package(output_path, sign_key)
            else:
                # Write empty signature field
                out.write(struct.pack('<I', 0))  # signature length = 0

        print(f'Package created: {output_path}')
        print(f'  Files: {len(self.files)}')
        print(f'  Manifest: {manifest_size} bytes')
        print(f'  Total size: {os.path.getsize(output_path)} bytes')

    def _sign_package(self, pkg_path, key_path):
        """Sign package with Ed25519 (placeholder - needs crypto lib)"""
        # TODO: Implement Ed25519 signing
        # For now, append dummy signature
        with open(pkg_path, 'ab') as f:
            f.write(struct.pack('<I', 64))
            f.write(b'\x00' * 64)  # dummy signature


def main():
    parser = argparse.ArgumentParser(description='Create .nxpkg package')
    parser.add_argument('staging_dir', help='Staging directory with manifest.json and files')
    parser.add_argument('output', help='Output .nxpkg file')
    parser.add_argument('--sign', help='Ed25519 private key for signing')
    args = parser.parse_args()

    builder = PackageBuilder(args.staging_dir)
    builder.build(args.output, args.sign)


if __name__ == '__main__':
    main()