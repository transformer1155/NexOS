#!/bin/bash
# Real AMD-V (SVM) bring-up test for NexOS.
#  - boots a COPY of build/os_v2.img under QEMU/KVM with the host AMD CPU
#  - the 64-bit kernel's svm_k64_bringup() runs VMRUN and writes LBA 2047
#  - tools/read_svm_log.py decodes the record from that same copy
set -uo pipefail
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/svm

IMG="build/svm/svm_qemu.img"
SER="build/svm/qemu_serial.log"
QERR="build/svm/qemu_stderr.log"
cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$QERR"

echo "=== booting NexOS under QEMU/KVM (-cpu host, nested AMD-V) ==="
echo "image: $IMG ($(stat -c%s "$IMG") bytes)"
timeout -s TERM 120 qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback \
    -m 4096 -display none -no-reboot \
    -serial "file:$SER" >"$QERR" 2>&1
qrc=$?
echo "QEMU_RC=$qrc"

echo
echo "=== [SVM64] serial lines ==="
grep -a "\[SVM64\]" "$SER" | head -60 || true
echo
echo "=== serial tail ==="
tail -20 "$SER" 2>/dev/null || true

echo
echo "=== SVM bring-up record (LBA 2047) ==="
python3 tools/read_svm_log.py "$IMG"
rc=$?
echo "READ_SVM_LOG_RC=$rc"
exit $rc
