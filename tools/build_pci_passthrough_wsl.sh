#!/bin/bash
# WSL build entry for Route B PCI-passthrough bring-up (stages 1-3).
cd /mnt/e/NexOS/NexOS || exit 9

echo "=== toolchain ==="
for t in nasm g++ ld objcopy python3; do
  p=$(command -v "$t" 2>/dev/null)
  echo "$t = ${p:-MISSING}"
done

# Shared-dir mtime lags: touch the kernel source so kernel64.o is rebuilt.
touch .attic64/kernel64.cpp Makefile

echo "=== build image ==="
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > build/pt_build_wsl.log 2>&1
rc=$?
echo BUILD_EXIT=$rc
grep -aE "error:|Error|undefined reference|Kernel64:" build/pt_build_wsl.log | tail -20
ls -l --time-style=+%H:%M:%S build/os_v2.img build/kernel64.bin 2>/dev/null
exit $rc
