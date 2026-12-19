#!/usr/bin/env bash
set -u
cd /mnt/e/NexOS/NexOS
make check-k64 > /tmp/k64check.log 2>&1 || true
grep 'Reproduce with:' /tmp/k64check.log | sed 's/^.*Reproduce with: //' > /tmp/k64cmd.txt
echo "cmd bytes: $(wc -c < /tmp/k64cmd.txt)"
bash /tmp/k64cmd.txt > /tmp/k64out.txt 2> /tmp/k64err.txt
echo "rc=$?"
echo "--- stderr ---"
head -40 /tmp/k64err.txt
