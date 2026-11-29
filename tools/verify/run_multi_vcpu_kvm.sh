#!/bin/bash
# ============================================================================
#  run_multi_vcpu_kvm.sh -- multi-vCPU device model acceptance
# ----------------------------------------------------------------------------
#  Boots os_v2.img with 0x5024=1.  The kernel builds TWO VMCBs, each with its
#  own nested page table and its own 2 MiB RAM window, and round-robins them.
#  Each vCPU stub increments a counter in its OWN memory and records the
#  vCPU id it read from its OWN "device register" page, which proves the two
#  address spaces are genuinely distinct.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/mc

IMG="build/mc/mc_kvm.img"
SER="build/mc/mc_serial.log"
QERR="build/mc/mc_qemu_stderr.log"

cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$QERR"

echo "=== launching QEMU/KVM with 0x5024=1 (multi-vCPU) ==="
timeout -s TERM 90 qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -device loader,addr=0x5024,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" >"$QERR" 2>&1
echo "qemu exit rc=$?"

echo
echo "=== [MC] evidence ==="
grep -a "\[MC\]" "$SER" || true

echo
echo "=== verification ==="
rc=0
check() { if grep -aFq "$1" "$SER"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
check "[MC] vcpu0: VMCB="                  "vCPU0 has its own VMCB + NPT + RAM"
check "[MC] vcpu1: VMCB="                  "vCPU1 has its own VMCB + NPT + RAM"
check "id_seen=AA000000"                   "vCPU0 only ever saw its own address space"
check "id_seen=AA000001"                   "vCPU1 only ever saw its own address space"
check "two VMCBs, two NPTs, round-robin scheduling: OK" \
                                           "both vCPUs made progress under round-robin"

# --- real-mode AP entry: the SIPI half of the SMP story -------------------
# A SIPI does not start a CPU at a 64-bit entry point.  It leaves it in real
# mode at CS:IP = vector<<12:0 with CR0.PE = 0, and that is the state VMRUN
# has to accept.  The stub at that page does `mov al,'A'; out 0xE9,al`, so
# seeing port 0xE9 with AL=0x41 proves both halves: the entry state is
# legal, and the CPU really executed 16-bit code at the SIPI page.
check "[MC] real-mode AP: exit=0000007B port=0x000000E9 al=0x00000041" \
                                           "AP entry state accepted by VMRUN (real mode, CR0.PE=0)"
check "cs=0x00000800 cs.base=0x00008000"    "AP entered at the SIPI vector page (vector 8 -> 0x8000)"
check "[MC] SIPI entry state (real mode, CR0.PE=0, vector 0x08): OK" \
                                           "16-bit code executed at the SIPI page"

echo
echo "ACCEPTANCE_RC=$rc"
exit $rc
