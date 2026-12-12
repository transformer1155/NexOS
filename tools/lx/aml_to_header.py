#!/usr/bin/env python3
"""Convert a compiled DSDT .aml into the C array embedded in svm/acpi_tables.h.

Prints the byte array (12 per line), the length, and verifies the ACPI
checksum so a bad blob can never be pasted in silently.

usage: aml_to_header.py nexos_lx.aml
"""
import sys

path = sys.argv[1]
d = open(path, 'rb').read()
total = sum(d) & 0xFF
if total != 0:
    print("FATAL: checksum byte does not seal the table (sum=0x%02X)" % total)
    sys.exit(1)
sig = d[0:4].decode('ascii', 'replace')
length = int.from_bytes(d[4:8], 'little')
if sig != 'DSDT' or length != len(d):
    print("FATAL: signature %r length %d vs file %d" % (sig, length, len(d)))
    sys.exit(1)
print("/* %s, %d bytes, checksum 0x%02X (valid) */" % (sig, len(d), d[9]))
out = []
for i in range(0, len(d), 12):
    chunk = d[i:i + 12]
    out.append("    " + " ".join("0x%02X," % b for b in chunk))
print("\n".join(out))
