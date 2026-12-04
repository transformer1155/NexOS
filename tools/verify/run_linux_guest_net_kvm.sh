#!/bin/bash
# ============================================================================
#  run_linux_guest_net_kvm.sh -- virtio-net acceptance
# ----------------------------------------------------------------------------
#  Proves the guest brings the network device up by itself:
#
#    /net.sh  -> insmod failover + net_failover + virtio_net (the module
#                dependency chain is real), ip link up, static address
#                10.0.2.15/24, then busybox ping 10.0.2.2 three times.
#
#  The peer is inside the VMM: it owns 10.0.2.2, answers ARP for it and
#  echoes ICMP.  That is the whole "network" -- no host socket, no SLIRP,
#  no TCP.  What this proves is narrower and real: the guest's own IP stack
#  negotiates virtio_net, sends Ethernet frames over our virtqueue and
#  accepts the replies.
#
#  No data disk is attached on purpose: /boot.sh short-circuits the ext4
#  stack when there is no disk, so the test costs one short boot instead of
#  two 14-minute ones.
#
#  Single vCPU by default, for speed: this test is about the virtio-net path,
#  not about SMP, and a second vCPU doubles HLT exits and roughly triples the
#  wall time.  Run with LXSMP=1 to attach the 0x5025 magic; 2-vCPU guests now
#  boot all the way to /init (run_linux_guest_smp_kvm.sh asserts CPU1 coming up
#  and the AP VMCB being built on the SIPI, which needs the LAPIC ICR
#  destination-mode handling in lx_route_ipi(): Linux sends IPIs in flat
#  LOGICAL mode, so ICR[19:12] is a cpu bitmap and not a physical apic id).
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-900}"
VMM="build/lxstor/net_vmm.img"
GDISK="build/lxstor/net_guest_disk.img"
TAG=1

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

cat > build/lxstor/net_cmd.txt <<'C1'
busybox sh /net.sh
poweroff
C1

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" build/lxstor/net_cmd.txt || exit 1
rm -f /tmp/net_ser_$TAG.log /tmp/net_con_$TAG.log
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:/tmp/net_ser_$TAG.log" \
    -serial "file:/tmp/net_con_$TAG.log" >/tmp/net_qerr_$TAG.log 2>&1
echo "boot qemu rc=$?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# --- our side of the wire: the device exists, and the guest configured it
ck /tmp/net_ser_1.log "[LX] net: virtio-net-mmio at 0xC0200200" \
                       "VMM exported the NIC at 0xC0200200 (GSI 6)"
ck /tmp/net_ser_1.log "mac=52:54:00:12:34:56" \
                       "the MAC came from the device config space"
# Two queues, so the driver really walked the mmio transport: rx is q0, tx q1.
ck /tmp/net_ser_1.log "[LX] net QUEUE_READY q=1" \
                       "guest programmed the transmit queue"
# --- the exchange itself, counted by the peer
ck /tmp/net_ser_1.log "[LX] net peer: arp reply #1" \
                       "peer answered the guest's ARP for 10.0.2.2"
ck /tmp/net_ser_1.log "[LX] net peer: icmp reply #3" \
                       "peer echoed three ICMP requests"
# --- and the guest took the completions instead of polling a dead line
ck /tmp/net_ser_1.log "[LX] net ACK #1" \
                       "guest acknowledged the device interrupt"
# --- guest-side facts
ck /tmp/net_con_1.log "[net] eth0 is present" \
                       "guest kernel bound virtio_net to eth0"
ck /tmp/net_con_1.log "[net] link up" \
                       "guest configured the address itself"
ck /tmp/net_con_1.log "3 packets transmitted, 3 packets received" \
                       "the guest's own ping reported 3/3"
ck /tmp/net_con_1.log "[net] net ready" \
                       "network bring-up script completed"

echo
echo "=== peer log (VMM serial) ==="
grep -a "\[LX\] net" /tmp/net_ser_1.log | head -20
echo
echo "=== guest console (net) ==="
grep -a "\[net\]\|packets transmitted\|eth0" /tmp/net_con_1.log | head -20
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
