#!/bin/bash
# ============================================================================
#  run_linux_guest_tcp_kvm.sh -- guest TCP/HTTP acceptance
# ----------------------------------------------------------------------------
#  Single boot, no data disk (so /boot.sh short-circuits the ext4 stack):
#
#    /tcp.sh -> /net.sh (failover stack, virtio_net, eth0 up, 10.0.2.15/24,
#                        default route via 10.0.2.2, ping 10.0.2.2 x3)
#           -> busybox wget -q -O /tmp/http.out http://10.0.2.2/
#           -> [tcp] body=NEXOS-TCP-OK
#
#  The HTTP peer is inside the VMM: it owns 10.0.2.2, answers ARP, echoes
#  ICMP, and terminates the TCP handshake + GET.  No host socket, no SLIRP.
#  The four [LX] net tcp markers are emitted by the VMM side of the wire;
#  the [tcp] markers are emitted by the guest itself over the console.
#
#  Log sampling uses grep -aF presence checks only: the serial console can
#  drop lines under load, so a strict count would make this test flaky.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
# Positional $2 stays the primary knob (same shape as the net acceptance);
# the env var override is only for the TIMEOUT=1 smoke check of this script.
TIMEOUT="${2:-${TIMEOUT:-1200}}"
VMM="build/lxstor/tcp_vmm.img"
GDISK="build/lxstor/tcp_guest_disk.img"
TAG=1

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

cat > build/lxstor/tcp_cmd.txt <<'C1'
busybox sh /tcp.sh
poweroff
C1

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" build/lxstor/tcp_cmd.txt || exit 1
rm -f /tmp/tcp_ser_$TAG.log /tmp/tcp_con_$TAG.log
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:/tmp/tcp_ser_$TAG.log" \
    -serial "file:/tmp/tcp_con_$TAG.log" >/tmp/tcp_qerr_$TAG.log 2>&1
echo "boot qemu rc=$?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# --- our side of the wire: the device exists and the guest drove it
ck /tmp/tcp_ser_1.log "[LX] net: virtio-net-mmio at 0xC0200200" \
                       "VMM exported the NIC at 0xC0200200 (GSI 6)"
ck /tmp/tcp_ser_1.log "mac=52:54:00:12:34:56" \
                       "the MAC came from the device config space"
ck /tmp/tcp_ser_1.log "[LX] net QUEUE_READY q=1" \
                       "guest programmed the transmit queue"
ck /tmp/tcp_ser_1.log "[LX] net peer: arp reply #1" \
                       "peer answered the guest's ARP for 10.0.2.2"
# --- the TCP exchange, marked by the peer in the VMM
ck /tmp/tcp_ser_1.log "[LX] net tcp SYN" \
                       "peer saw the guest's TCP SYN"
ck /tmp/tcp_ser_1.log "[LX] net tcp EST" \
                       "peer completed the three-way handshake"
ck /tmp/tcp_ser_1.log "[LX] net tcp GET" \
                       "peer received the HTTP GET"
ck /tmp/tcp_ser_1.log "[LX] net tcp FIN" \
                       "peer saw the connection close"
# --- guest-side facts: link first, then the fetched body
ck /tmp/tcp_con_1.log "[net] eth0 is present" \
                       "guest kernel bound virtio_net to eth0"
ck /tmp/tcp_con_1.log "[net] link up" \
                       "guest configured the address itself"
ck /tmp/tcp_con_1.log "3 packets transmitted, 3 packets received" \
                       "the guest's own ping reported 3/3"
ck /tmp/tcp_con_1.log "[net] net ready" \
                       "network bring-up script completed"
ck /tmp/tcp_con_1.log "[tcp] fetching http://10.0.2.2/" \
                       "guest issued the HTTP request"
ck /tmp/tcp_con_1.log "[tcp] body=NEXOS-TCP-OK" \
                       "guest fetched the exact expected body"
ck /tmp/tcp_con_1.log "[tcp] ready" \
                       "guest TCP script completed"

echo
echo "=== peer log (VMM serial) ==="
grep -a "\[LX\] net" /tmp/tcp_ser_1.log | head -30
echo
echo "=== guest console (tcp) ==="
grep -a "\[net\]\|\[tcp\]\|packets transmitted" /tmp/tcp_con_1.log | head -30
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
