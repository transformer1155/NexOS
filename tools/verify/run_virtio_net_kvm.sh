#!/bin/bash
# ============================================================================
#  run_virtio_net_kvm.sh -- NexOS virtio-net (PCI) acceptance
# ----------------------------------------------------------------------------
#  Boots os_v2.img with a QEMU virtio-net-pci NIC (user-mode backend, gateway
#  10.0.2.2) and boot flag 0x5027=1, which triggers the opt-in ICMP echo
#  self-test in .attic64/kernel64.cpp.  No Linux guest is booted here: the
#  virtio-net PCI driver under test lives inside NexOS itself.
#
#  Device choice: TRANSITIONAL virtio-net-pci is preferred.  Our driver
#  programs the legacy IO BAR and recognizes device ids 0x1000/0x1041, so the
#  transitional device is the reliable way to guarantee that legacy IO BAR
#  exists (verified on QEMU 11.1.0; -device help lists it as a PCI device).
#  Fallback if transitional will not start on another QEMU build:
#  -device virtio-net-pci,netdev=vio0,disable-modern=on,disable-legacy=off
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

IMG="${1:-build/os_v2.img}"
TIMEOUT="${2:-300}"
TAG=1
LOG="/tmp/vionet_ser_$TAG.log"
QERR="/tmp/vionet_qerr_$TAG.log"

[ -f "$IMG" ] || { echo "FATAL: no image $IMG"; exit 2; }
rm -f "$LOG" "$QERR"

echo "=== launching QEMU/KVM with virtio-net-pci-transitional + 0x5027=1 ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -netdev user,id=vio0 \
    -device virtio-net-pci-transitional,netdev=vio0 \
    -device loader,addr=0x5027,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$LOG" >"$QERR" 2>&1
echo "boot qemu rc=$?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# --- driver selection and probe -------------------------------------------
ck "$LOG" "[NET] Using virtio-net PCI driver" \
    "net_init selected the virtio-net PCI driver"
ck "$LOG" "[VIO] virtio-net initialized" \
    "virtio-net probe succeeded"
ck "$LOG" "[VIO] PCI dev=" \
    "PCI device id printed"
ck "$LOG" "[VIO] rings qsz=" \
    "virtqueue rings initialized"
# --- opt-in ICMP echo self-test -------------------------------------------
ck "$LOG" "[VIO-TEST] ping gateway begin" \
    "boot flag 0x5027 triggered the ping self-test"
ck "$LOG" "[PING] target 10.0.2.2" \
    "ping target is the SLIRP gateway"
ck "$LOG" "[VIO-TEST] ping gateway PASS" \
    "gateway echoed our ICMP request back"
# --- this script does not boot an L2 Linux guest ---------------------------
if grep -aqF '[LX]' "$LOG"; then
    echo "FAIL: no [LX] guest lines expected in this script"
    rc=1
else
    echo "PASS: no [LX] guest lines (NexOS driver, not L2 guest)"
fi

echo
echo "=== NexOS serial (virtio-net) ==="
grep -aE '\[(NET|VIO|VIO-TEST|PING)\]' "$LOG" | head -40 || true
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
