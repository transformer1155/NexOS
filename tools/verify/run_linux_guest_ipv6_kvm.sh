#!/bin/bash
# ============================================================================
#  run_linux_guest_ipv6_kvm.sh -- guest IPv6/ND acceptance
# ----------------------------------------------------------------------------
#  Single boot, no data disk (so /boot.sh short-circuits the ext4 stack):
#
#    /ipv6.sh -> /net.sh (failover stack, virtio_net, eth0 up, 10.0.2.15/24,
#                         default route via 10.0.2.2, ping 10.0.2.2 x3)
#            -> if_inet6 / state UP, address in 2001:db8::/64 (RA or fallback)
#            -> busybox ip -6 neigh show dev eth0
#            -> busybox ping6 -c 3 -W 2 2001:db8::2
#            -> [ipv6] neigh 2001:db8::2 lladdr 52:54:00:ab:cd:ef
#            -> [ipv6] MATCH
#
#  The IPv6 peer (RS/RA/NS/NA and ICMPv6 echo) lives inside the VMM: it owns
#  2001:db8::2.  The [LX] net6 markers are emitted by the VMM side of the
#  wire; the [ipv6] markers are emitted by the guest itself over the console.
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
VMM="build/lxstor/ipv6_vmm.img"
GDISK="build/lxstor/ipv6_guest_disk.img"
TAG=1

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

cat > build/lxstor/ipv6_cmd.txt <<'C1'
busybox sh /ipv6.sh
poweroff
C1

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" build/lxstor/ipv6_cmd.txt || exit 1
rm -f /tmp/ipv6_ser_$TAG.log /tmp/ipv6_con_$TAG.log
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:/tmp/ipv6_ser_$TAG.log" \
    -serial "file:/tmp/ipv6_con_$TAG.log" >/tmp/ipv6_qerr_$TAG.log 2>&1
echo "boot qemu rc=$?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# --- our side of the wire: the device exists and the guest drove it ---
ck /tmp/ipv6_ser_1.log "[LX] net: virtio-net-mmio at 0xC0200200" \
                       "VMM exported the NIC at 0xC0200200 (GSI 6)"
ck /tmp/ipv6_ser_1.log "mac=52:54:00:12:34:56" \
                       "the MAC came from the device config space"
ck /tmp/ipv6_ser_1.log "[LX] net QUEUE_READY q=1" \
                       "guest programmed the transmit queue"
# --- IPv6/ND exchange, marked by the peer in the VMM ---
ck /tmp/ipv6_ser_1.log "[LX] net6 peer: RS #1" \
                       "peer saw the guest's router solicitation"
ck /tmp/ipv6_ser_1.log "[LX] net6 peer: RA #1" \
                       "peer advertised the 2001:db8::/64 prefix"
ck /tmp/ipv6_ser_1.log "[LX] net6 peer: NA #1" \
                       "peer answered the guest's neighbour solicitation"
ck /tmp/ipv6_ser_1.log "[LX] net6 peer: echo6 reply #1" \
                       "peer replied to the guest's ICMPv6 echo request"
# --- guest-side facts: kernel IPv6, link, address, ND and ping6 ---
ck /tmp/ipv6_con_1.log "[net] net ready" \
                       "IPv4 bring-up (net.sh) completed"
ck /tmp/ipv6_con_1.log "[ipv6] reusing net.sh" \
                       "guest reused the proven net.sh stage"
ck /tmp/ipv6_con_1.log "[ipv6] if_inet6 present" \
                       "guest kernel has IPv6 enabled on eth0"
ck /tmp/ipv6_con_1.log "[ipv6] link up" \
                       "eth0 is up"
ck /tmp/ipv6_con_1.log "2001:db8" \
                       "guest holds a 2001:db8::/64 global address"
ck /tmp/ipv6_con_1.log "3 packets transmitted, 3 packets received" \
                       "the guest's own ping6 reported 3/3"
ck /tmp/ipv6_con_1.log "[ipv6] neigh 2001:db8::2 lladdr 52:54:00:ab:cd:ef" \
                       "the neighbour table holds the peer's lladdr"
ck /tmp/ipv6_con_1.log "[ipv6] MATCH" \
                       "guest declared the IPv6 exchange a match"
ck /tmp/ipv6_con_1.log "[ipv6] ready" \
                       "guest IPv6 script completed"

echo
echo "=== peer log (VMM serial) ==="
grep -a "\[LX\] net" /tmp/ipv6_ser_1.log | head -30
echo
echo "=== guest console (ipv6) ==="
grep -a "\[net\]\|\[ipv6\]\|packets transmitted" /tmp/ipv6_con_1.log | head -30
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
