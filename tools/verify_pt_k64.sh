#!/bin/bash
cd /mnt/e/NexOS/NexOS || exit 9
echo "=== check-k64 undefined symbols ==="
bash tools/check_k64_undefined.sh 2>&1 | tail -6
echo "=== kernel fit ==="
bash tools/verify/check_k64_fit.sh 2>&1 | tail -6
