#!/bin/bash
cd /media/sf_NexOS/NexOS
make check-k64 > /tmp/check_k64_arch.log 2>&1
echo CHECK_EXIT=$?
tail -12 /tmp/check_k64_arch.log
echo "=== icall count ==="
python3 tools/count_icalls.py 2>/dev/null || true
