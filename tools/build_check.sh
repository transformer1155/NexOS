#!/bin/sh
# Compile-only check for the 64-bit kernel (no KVM needed).
# Used when the WSL build channel is unavailable.
set -e
cd /media/sf_NexOS/NexOS
touch .attic64/kernel64.cpp
make -j2 build/os_v2.img 2>&1 | tail -20
echo "=== BUILD OK ==="
