#!/bin/bash
# ============================================================================
#  run_linux_guest_udp_kvm.sh -- guest DHCP / DNS / UDP-echo acceptance
# ----------------------------------------------------------------------------
#  Single boot, no data disk (so /boot.sh short-circuits the ext4 stack):
#
#    /udp.sh -> failover -> net_failover -> virtio_net, eth0 up
#            -> busybox udhcpc -i eth0 -n -q -s /udhcpc.script -t 5 -T 2
#               (the hook applies 10.0.2.15/24, default via 10.0.2.2,
#                DNS 10.0.2.2 -- no static address anywhere in udp.sh)
#            -> busybox ip addr show eth0 / ip route
#            -> busybox nslookup nexos.test 10.0.2.2
#            -> /udp_echo: UDP datagram to 10.0.2.2:7 from port 45678
#            -> [udp] body=NEXOS-UDP-OK -> [udp] MATCH
#
#  The DHCP server, DNS responder and UDP echo peer all live inside the VMM:
#  it owns 10.0.2.2.  The [LX] net udp markers are emitted by the VMM side
#  of the wire; the [udp] markers are emitted by the guest over the console.
#
#  Log sampling uses grep -aF presence checks only: the serial console can
#  drop lines under load, so a strict count would make this test flaky.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1200}}"
VMM="build/lxstor/udp_vmm.img"
GDISK="build/lxstor/udp_guest_disk.img"
TAG=1

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

cat > build/lxstor/udp_cmd.txt <<'C1'
busybox sh /udp.sh
poweroff
C1

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" build/lxstor/udp_cmd.txt || exit 1
rm -f /tmp/udp_ser_$TAG.log /tmp/udp_con_$TAG.log
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:/tmp/udp_ser_$TAG.log" \
    -serial "file:/tmp/udp_con_$TAG.log" >/tmp/udp_qerr_$TAG.log 2>&1
echo "boot qemu rc=$?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# --- our side of the wire: the VMM peer really handled each UDP stage ---
ck /tmp/udp_ser_1.log "[LX] net udp: DHCP discover #1" \
                       "peer saw the guest's DHCP Discover"
ck /tmp/udp_ser_1.log "[LX] net udp: DHCP offer #1" \
                       "peer sent the DHCP Offer"
ck /tmp/udp_ser_1.log "[LX] net udp: DHCP request #1" \
                       "peer saw the guest's DHCP Request"
ck /tmp/udp_ser_1.log "[LX] net udp: DHCP ack #1" \
                       "peer sent the DHCP Ack"
ck /tmp/udp_ser_1.log "[LX] net udp: DNS query #1" \
                       "peer saw the guest's DNS query for nexos.test"
ck /tmp/udp_ser_1.log "[LX] net udp: DNS answer #1" \
                       "peer answered the DNS query with 10.0.2.2"
ck /tmp/udp_ser_1.log "[LX] net udp: echo #1" \
                       "peer received and echoed the UDP datagram"

# --- guest-side facts: DHCP, address, DNS answer, echoed body, verdict ---
ck /tmp/udp_con_1.log "[udp] eth0 up" \
                       "guest brought eth0 up without a static address"
ck /tmp/udp_con_1.log "[udp] bound ip=10.0.2.15" \
                       "udhcpc hook installed the leased address"
ck /tmp/udp_con_1.log "[udp] udhcpc exit=0" \
                       "udhcpc obtained a lease and exited cleanly"
ck /tmp/udp_con_1.log "10.0.2.15" \
                       "guest's own ip addr output shows 10.0.2.15"
ck /tmp/udp_con_1.log "[udp] dns answer ok" \
                       "guest resolved nexos.test to 10.0.2.2 over UDP"
ck /tmp/udp_con_1.log "[udp] echo body=NEXOS-UDP-OK" \
                       "guest printed the exact echoed datagram body"
ck /tmp/udp_con_1.log "[udp] echo ok" \
                       "guest got NEXOS-UDP-OK back from the UDP echo peer"
ck /tmp/udp_con_1.log "[udp] MATCH" \
                       "guest declared the DHCP/DNS/UDP exchange a match"
ck /tmp/udp_con_1.log "[udp] ready" \
                       "guest UDP script completed"

echo
echo "=== peer log (VMM serial) ==="
grep -a "\[LX\] net" /tmp/udp_ser_1.log | head -30
echo
echo "=== guest console (udp) ==="
grep -a "\[udp\]\|Address: 10.0.2.2\|inet 10.0.2.15" /tmp/udp_con_1.log | head -30
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
