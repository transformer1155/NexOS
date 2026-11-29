#!/bin/bash
cd /mnt/e/NexOS/NexOS || exit 9
echo "=== check-k64 ==="
make check-k64 2>&1 | tail -30
echo "CHECK_K64_EXIT=${PIPESTATUS[0]}"
echo "=== kernel fit ==="
bash tools/verify/check_k64_fit.sh 2>&1 | tail -20
echo "=== image size ==="
stat -c '%n %s bytes' build/os_v2.img build/kernel64.bin build/sfs.img
