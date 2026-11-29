#!/bin/bash
# ============================================================================
#  run_linux_guest_ipv6_bridge_kvm.sh -- stage 18A acceptance
#  IPv6 / ND / ping6 over the REAL QEMU SLIRP link, via the stage-17
#  L1 host-NIC transparent bridge (QEMU loader 0x5026 = 1).
#
#  Path under test:
#    libslirp IPv6 RA (fe80::2, prefix fec0::/64 onlink+auto)
#      -> QEMU NE2000 ISA (netdev n0)
#      -> NexOS L1 net_poll()/g_net_bridge_rx_hook()
#      -> L2 Linux guest eth0 (virtio-net-mmio, MAC 52:54:00:12:34:56)
#
#  The synthetic stage-11..15 peer (MAC 52:54:00:AB:CD:EF, prefix 2001:db8::/64)
#  is bypassed; reverse assertions prove it is absent from all evidence.
#
#  Evidence channels, all independent:
#    SER  VMM/NexOS serial  -- bridge enabled, tx/rx counters
#    CON  guest console     -- ip -6 addr/route/neigh, ping6 exit
#    PCAP host-side filter-dump on netdev=n0, read with tcpdump -nn
#
#  No tools/lx/* file is modified: the guest command table below is embedded
#  in this script and becomes the LXC1 key block of the guest disk.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-900}}"
VMM="build/lxstor/ipv6b_vmm.img"
GDISK="build/lxstor/ipv6b_guest_disk.img"
TAG=1
SER="/tmp/ipv6b_ser_$TAG.log"
CON="/tmp/ipv6b_con_$TAG.log"
QERR="/tmp/ipv6b_qerr_$TAG.log"
PCAP="/tmp/ipv6b_pcap_$TAG.pcap"
PCAP_DUMP="/tmp/ipv6b_pcap_$TAG.txt"
CMD="build/lxstor/ipv6b_cmd.txt"

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }
[ -f build/os_v2.img ] || { echo "FATAL: no VMM image"; exit 2; }

# Guest-side command table.  Every line is <= 159 bytes (init.c line[160])
# and the whole block is <= 504 bytes (mkdisk.py LXC1 limit).  No static
# IPv6 address is added: any fec0:: address can ONLY have come from SLAAC.
# Deliberately NO `sleep`: the VMM charges a timer wakeup for each one and
# stops the run at 10002 acknowledged timer interrupts -- a wait loop here
# consumed the whole budget before ping6 could even start (run-1 finding).
cat > "$CMD" <<'C1'
busybox sh /net.sh
busybox ip -6 addr show dev eth0
busybox ip -6 route
busybox ping6 -c 3 -W 2 -I eth0 fe80::2
busybox ip -6 neigh show dev eth0
poweroff
C1
CBYTES=$(wc -c < "$CMD")
if [ "$CBYTES" -gt 504 ]; then echo "FATAL: guest command block $CBYTES > 504"; exit 2; fi
echo "guest command block: $CBYTES bytes"

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$CMD" || exit 1
rm -f "$SER" "$CON" "$QERR" "$PCAP" "$PCAP_DUMP"

echo "=== launching QEMU/KVM: NE2000 + SLIRP + 0x5026 bridge + filter-dump ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev user,id=n0 \
    -net nic,model=ne2k_isa,netdev=n0 \
    -object filter-dump,id=ipv6b_pcap,netdev=n0,file="$PCAP" \
    -device loader,addr=0x5026,data=1,data-len=1 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" \
    -serial "file:$CON" >"$QERR" 2>&1
QEMU_RC=$?
echo "boot qemu rc=$QEMU_RC"

# -vvv is required: plain `-nn` prints "router advertisement, length 56"
# but does NOT decode the Prefix Information option.  The extra verbosity
# makes the fec0::/64 onlink+auto assertion independently checkable.
tcpdump -r "$PCAP" -nn -vvv > "$PCAP_DUMP" 2>/dev/null || true
[ -s "$PCAP_DUMP" ] || echo "WARNING: pcap dump empty; is tcpdump/filter-dump available?"

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }
ck_pcap() {
    if grep -aqF "$1" "$PCAP_DUMP"; then
        echo "PASS: $2"
        echo "      pcap: $(grep -aF "$1" "$PCAP_DUMP" | head -1)"
    else
        echo "FAIL: $2"
        rc=1
    fi
}
ck_pcap_pair() {
    if grep -aqF "$1" "$PCAP_DUMP" && grep -aqF "$2" "$PCAP_DUMP"; then
        echo "PASS: $3"
        echo "      pcap: $(grep -aF "$1" "$PCAP_DUMP" | head -1)"
        echo "      pcap: $(grep -aF "$2" "$PCAP_DUMP" | head -1)"
    else
        echo "FAIL: $3"
        rc=1
    fi
}
ck_count() {
    local file="$1" pattern="$2" desc="$3" v
    v=$(grep -aoE "$pattern" "$file" 2>/dev/null | sed -E 's/.*=//' | sort -nr | head -1)
    if [ -n "$v" ] && [ "$v" -gt 0 ] 2>/dev/null; then
        echo "PASS: $desc (value=$v)"
    else
        echo "FAIL: $desc (no positive integer; got '${v:-none}')"
        rc=1
    fi
}

echo
echo "=== VMM serial / bridge assertions ==="
ck "$SER" "[NET] NE2000 initialized, MAC=" \
   "B1: L1 NE2000 initialized"
ck "$SER" "[NET] Bridge mode: L1 not claiming 10.0.2.15" \
   "B2: NexOS L1 is in transparent bridge mode"
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: B3: bridge enabled exactly once (count=1)"
else
    echo "FAIL: B3: bridge enabled count=${enabled:-0} (expected exactly 1)"
    rc=1
fi
ck_count "$SER" '\[BRIDGE\] tx=[0-9]+' "B4: guest frames reached the L1 NIC (tx > 0)"
ck_count "$SER" '\[BRIDGE\] rx=[0-9]+' "B5: SLIRP frames were injected into the guest (rx > 0)"
ck "$SER" "[BRIDGE] stats tx=" \
   "B6: bridge aggregate stats printed"

echo
echo "=== guest console / IPv6 assertions ==="
ck "$CON" "[net] net ready" \
   "G1: IPv4 bring-up via /net.sh completed"
ck "$CON" "3 packets transmitted, 3 packets received" \
   "G2: guest IPv4 ping to real SLIRP 10.0.2.2 succeeded"
ck "$CON" "ip -6 addr show dev eth0" \
   "G3: guest executed ip -6 addr show dev eth0"
ck "$CON" "inet6" \
   "G4: kernel exposes IPv6 addresses on eth0"
if grep -aqF 'inet6 fec0' "$CON"; then
    echo "PASS: G5: guest acquired a fec0::/64 address via SLAAC (scope site, dynamic)"
    echo "      guest: $(grep -aF 'inet6 fec0' "$CON" | head -1)"
else
    echo "FAIL: G5: no fec0::/64 SLAAC address in guest (RA did not reach guest IPv6 stack)"
    rc=1
fi
ck "$CON" "fec0::" \
   "G6: fec0:: prefix present in guest IPv6 evidence"
ck "$CON" "PING fe80::2" \
   "G7: guest actually ran ping6 to real SLIRP fe80::2"
# Two full 3/3 lines are required: one from net.sh's IPv4 ping, one from
# ping6.  A single line would be a false positive for the IPv6 echo test.
p33=$(grep -acF '3 packets transmitted, 3 packets received' "$CON" 2>/dev/null || true)
if [ "$p33" -ge 2 ]; then
    echo "PASS: G8: ping6 reported 3/3 (two 3/3 lines: IPv4 + IPv6) (count=$p33)"
else
    echo "FAIL: G8: ping6 3/3 missing (3/3 line count=${p33:-0}, expected >= 2)"
    rc=1
fi
# busybox `ip -6 neigh show dev eth0` omits the literal "dev eth0" in its
# output, so match the address+lladdr pair only (G10 pins the lladdr value).
ck "$CON" "fe80::2 lladdr" \
   "G9: guest neighbour table holds an entry for real SLIRP fe80::2"
ck "$CON" "52:56:00:00:00:02" \
   "G10: guest neighbour lladdr is real SLIRP 52:56:00:00:00:02"
if grep -aqF '2001:db8' "$CON"; then
    echo "FAIL: G11: synthetic prefix 2001:db8:: appeared in guest console"
    rc=1
else
    echo "PASS: G11: synthetic prefix 2001:db8:: absent from guest console"
fi
if grep -aiqF '52:54:00:ab:cd:ef' "$SER" "$CON"; then
    echo "FAIL: G12: synthetic peer MAC 52:54:00:ab:cd:ef present (old path used)"
    rc=1
else
    echo "PASS: G12: synthetic peer MAC absent from guest/VMM logs"
fi

echo
echo "=== host-side pcap assertions (tcpdump -r, packet-level hard evidence) ==="
ck_pcap "ICMP6, router solicitation" \
        "P1: guest emitted Router Solicitation"
ck_pcap_pair "ICMP6, router advertisement" "fe80::2 > ff02::1" \
        "P2: real SLIRP sent Router Advertisement from fe80::2 to ff02::1"
ck_pcap_pair "prefix info option (3)" "fec0::/64, Flags [onlink, auto]" \
        "P3: SLIRP RA carries fec0::/64 onlink+auto Prefix Information option"
ck_pcap_pair "ICMP6, neighbor solicitation" "who has fe80::2" \
        "P4: guest sent Neighbor Solicitation for real SLIRP fe80::2"
ck_pcap_pair "ICMP6, neighbor advertisement" "tgt is fe80::2" \
        "P5: real SLIRP answered with Neighbor Advertisement for fe80::2"
ck_pcap_pair "ICMP6, echo request" "fe80::5054:ff:fe12:3456 > fe80::2" \
        "P6: guest sent ICMPv6 echo request to real SLIRP"
ck_pcap_pair "ICMP6, echo reply" "fe80::2 > fe80::5054:ff:fe12:3456" \
        "P7: real SLIRP returned ICMPv6 echo reply to guest"
echo "ICMPv6 raw lines from pcap (diagnosis):"
grep -aE 'ICMP6' "$PCAP_DUMP" | head -20 || true
if grep -aqF '2001:db8' "$PCAP_DUMP"; then
    echo "FAIL: P8: synthetic prefix 2001:db8:: appeared in pcap"
    rc=1
else
    echo "PASS: P8: synthetic prefix 2001:db8:: absent from pcap"
fi
if grep -aiqF '52:54:00:ab:cd:ef' "$PCAP_DUMP"; then
    echo "FAIL: P9: synthetic peer MAC appeared in pcap"
    rc=1
else
    echo "PASS: P9: synthetic peer MAC absent from pcap"
fi

echo
echo "=== VMM serial (bridge) ==="
grep -aE '\[NET\]|\[BRIDGE\]' "$SER" | head -30 || true
echo
echo "=== guest console (IPv6 / ping6) ==="
tr -d '\r' < "$CON" | grep -aE 'ipv6|inet6|fe80|fec0|packets transmitted|neigh|\[net\]' | head -60 || true
echo
echo "=== diagnosis: multicast RA vs bridge rx ==="
echo "RA frames on the wire (pcap): $(grep -acF 'router advertisement' "$PCAP_DUMP" 2>/dev/null || true)"
echo "RS frames on the wire (pcap): $(grep -acF 'router solicitation' "$PCAP_DUMP" 2>/dev/null || true)"
grep -aE '\[BRIDGE\] stats' "$SER" | tail -1 || true
echo "net.cpp:250 bridge RCR = 0x04|0x08|0x10 (QEMU promiscuous bit 0x10 set)"
echo "page1 I/O 0x08..0x0f maps to EN1_MULT=0x18..0x1f (QEMU matches offset | page<<4)."
echo
echo "=== artifacts ==="
echo "cmd: $CMD ($CBYTES bytes) ; guest disk: $GDISK"
echo "logs: $SER $CON $QERR"
echo "pcap: $PCAP ; tcpdump dump: $PCAP_DUMP"
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
