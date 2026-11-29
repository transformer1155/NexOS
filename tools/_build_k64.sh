#!/usr/bin/env bash
# Temp build helper for the ring-3 port (not part of the build).
cd /mnt/e/NexOS/NexOS || exit 1
make build/os_v2.img > build/build64.log 2>&1
RC=$?
echo "make rc=$RC" >> build/build64.log
tail -25 build/build64.log
