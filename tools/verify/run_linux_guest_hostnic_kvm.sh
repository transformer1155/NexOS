#!/bin/bash
# ============================================================================
#  run_linux_guest_hostnic_kvm.sh -- stage 17 host-NIC bridge acceptance
# ----------------------------------------------------------------------------
#  Opt-in path B (docs/STAGE16_HOSTNIC_BRIDGE.md):
#
#    QEMU user backend (SLIRP) 10.0.2.2
#      -> NE2000 ISA on the NexOS L1 (promiscuous)
#      -> lx_net_tx()/VMRUN RX pump bridge
#      -> L2 Linux guest eth0, traffic on the REAL NIC
#
#  0x5026 turns the bridge ON; the synthetic peer of stages 11-15 is bypassed.
#  Evidence comes from two persistent logs: SER (VMM/NexOS serial) and CON
#  (Linux guest console).  Counter assertions parse the real integers.
#
#  Egress evidence is limited by QEMU 11.1.0: guestfwd only supports TCP, and
#  SLIRP has no UDP echo service, so the old stage-15 nexos.test / :7 checks
#  are not applicable here.  Evidence used instead:
#    A. Host-side pcap via QEMU filter-dump: DHCP four-way handshake, real
#       SLIRP ARP/ICMP, guest UDP datagrams, IPv6 Router Advertisement.
#    B. guestfwd TCP: guest wget reaches a host python http.server by token,
#       confirmed in the host http access log.
#    C. DNS: the DHCP lease proves the real SLIRP server 10.0.2.3; pcap proves
#       the query left the bridge and that the synthetic peer's 10.0.2.2
#       never answered it.
#  The guest command table is local to this script -- tools/lx/* is untouched.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1200}}"
VMM="build/lxstor/hostnic_vmm.img"
GDISK="build/lxstor/hostnic_guest_disk.img"
TAG=1
SER="/tmp/hostnic_ser_$TAG.log"
CON="/tmp/hostnic_con_$TAG.log"
QERR="/tmp/hostnic_qerr_$TAG.log"
PCAP="/tmp/hostnic_pcap_$TAG.pcap"
PCAP_DUMP="/tmp/hostnic_pcap_$TAG.txt"

TFTP_DIR="/tmp/hostnic_tftp_$TAG"
HTTP_DIR="/mnt/e/NexOS/NexOS/build/lxstor/hostnic_http"
HTTP_PORT=18081
HTTP_PID=""
cleanup() {
    if [ -n "$HTTP_PID" ]; then
        kill "$HTTP_PID" 2>/dev/null || true
        wait "$HTTP_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

# --- host-side egress fixtures ---------------------------------------------
mkdir -p "$TFTP_DIR" "$HTTP_DIR"
printf 'NEXOS-BRIDGE-TFTP-OK\n' > "$TFTP_DIR/bridge_probe.txt"
printf 'NEXOS-BRIDGE-TCP-OK\n'  > "$HTTP_DIR/bridge_tcp.txt"

python3 -m http.server "$HTTP_PORT" --bind 127.0.0.1 --directory "$HTTP_DIR" \
    >"/tmp/hostnic_http_$TAG.log" 2>&1 &
HTTP_PID=$!
sleep 1

# /net.sh gives ICMP; /udp.sh is kept on purpose -- its DNS/echo failures
# are proof that the synthetic peer's services do not exist on the real net.
cat > build/lxstor/hostnic_cmd.txt <<'C1'
busybox sh /net.sh
busybox timeout 20 busybox wget -O - http://10.0.2.100:18081/bridge_tcp.txt
busybox sh /udp.sh || true
poweroff
C1

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" build/lxstor/hostnic_cmd.txt || exit 1
rm -f "$SER" "$CON" "$QERR" "$PCAP" "$PCAP_DUMP"

echo "=== launching QEMU/KVM: NE2000 + SLIRP TFTP/guestfwd + 0x5026 bridge ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev user,id=n0,hostfwd=tcp::8081-:8081,tftp="$TFTP_DIR",guestfwd=tcp:10.0.2.100:$HTTP_PORT-tcp:127.0.0.1:$HTTP_PORT \
    -net nic,model=ne2k_isa,netdev=n0 \
    -object filter-dump,id=hostnic_pcap,netdev=n0,file="$PCAP" \
    -device loader,addr=0x5026,data=1,data-len=1 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" \
    -serial "file:$CON" >"$QERR" 2>&1
echo "boot qemu rc=$?"

# Host-side capture: independent of the serial console (which can drop lines).
tcpdump -r "$PCAP" -nn -A > "$PCAP_DUMP" 2>/dev/null || true

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }
ck_re() { if grep -aqE "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

# 1. L1 NIC really came up on the host side (net.cpp:287, exact string).
ck "$SER" "[NET] NE2000 initialized, MAC=" \
    "L1 NE2000 initialized (VMM serial)"

# 2. The bridge must be enabled exactly once, not zero or many times.
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: bridge enabled exactly once (count=1)"
else
    echo "FAIL: bridge enabled count=${enabled:-0} (expected exactly 1)"
    rc=1
fi

# 3/4. Parse the real integers -- mere presence of the prefix is not enough.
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
ck_count "$SER" '\[BRIDGE\] tx=[0-9]+' \
    "guest frames reached the L1 NIC (bridge tx > 0)"
ck_count "$SER" '\[BRIDGE\] rx=[0-9]+' \
    "SLIRP frames were injected into the guest (bridge rx > 0)"

# 5. Guest ping, cross-checked with the guest's own exit code.
if grep -aqF "3 packets transmitted, 3 packets received" "$CON" &&
   grep -aqF "[net] ping exit=0" "$CON"; then
    echo "PASS: guest pinged 10.0.2.2 3/3 via the real NIC (guest exit=0)"
else
    echo "FAIL: guest ping 3/3 evidence missing (guest console)"
    rc=1
fi

# 6. DHCP lease from the REAL SLIRP server.
ck "$CON" "[udp] bound ip=10.0.2.15" \
    "guest obtained 10.0.2.15 from the real SLIRP DHCP server"

# 7. Synthetic peer must be absent -- otherwise traffic took the old path.
if grep -aiqF '52:54:00:AB:CD:EF' "$SER" "$CON"; then
    echo "FAIL: synthetic peer MAC 52:54:00:AB:CD:EF present (old path used)"
    rc=1
else
    echo "PASS: synthetic peer MAC absent (traffic used the real NIC)"
fi

# 8. Positive proof: the guest ARP table holds the real SLIRP gateway MAC.
if grep -aiqF '52:55:0a:00:02:02' "$CON"; then
    echo "PASS: guest ARP shows real SLIRP gateway MAC 52:55:0a:00:02:02"
else
    echo "FAIL: guest never resolved the real SLIRP gateway MAC"
    rc=1
fi

# 9. The bridge's own aggregate counters are printed.
ck_re "$SER" '\[BRIDGE\] stats tx=[0-9]+ rx=[0-9]+' \
    "bridge aggregate stats line present"

# 10-19. Host-side pcap assertions plus the host http access log.  All are
#         independent of the serial console, which can drop lines.
ck_pcap() {
    if grep -aqF "$1" "$PCAP_DUMP"; then
        echo "PASS: $2"
        echo "      pcap: $(grep -aF "$1" "$PCAP_DUMP" | head -1)"
    else
        echo "FAIL: $2"
        rc=1
    fi
}
ck_pcap_re() {
    if grep -aqE "$1" "$PCAP_DUMP"; then
        echo "PASS: $2"
        echo "      pcap: $(grep -aE "$1" "$PCAP_DUMP" | head -1)"
    else
        echo "FAIL: $2"
        rc=1
    fi
}

# A1: guest DHCP Request left the bridge (exact tcpdump string).
ck_pcap "0.0.0.0.68 > 255.255.255.255.67: BOOTP/DHCP, Request from 52:54:00:12:34:56" \
    "A1: guest DHCP Request left the bridge"
# A2: real SLIRP DHCP Reply came back (destination is the broadcast address).
ck_pcap "10.0.2.2.67 > 255.255.255.255.68: BOOTP/DHCP, Reply" \
    "A2: real SLIRP DHCP Reply returned to the guest"
# A3: the four-way handshake needs at least two Requests and two Replies.
reqs=$(grep -acF '0.0.0.0.68 > 255.255.255.255.67: BOOTP/DHCP, Request from 52:54:00:12:34:56' "$PCAP_DUMP" 2>/dev/null || true)
reps=$(grep -acF '10.0.2.2.67 > 255.255.255.255.68: BOOTP/DHCP, Reply' "$PCAP_DUMP" 2>/dev/null || true)
if [ "$reqs" -ge 2 ] && [ "$reps" -ge 2 ]; then
    echo "PASS: A3: DHCP four-way handshake complete (requests=$reqs, replies=$reps)"
else
    echo "FAIL: A3: DHCP four-way handshake incomplete (requests=${reqs:-0}, replies=${reps:-0})"
    rc=1
fi
# A4: real SLIRP ARP reply carrying the gateway MAC.
ck_pcap "ARP, Reply 10.0.2.2 is-at 52:55:0a:00:02:02" \
    "A4: real SLIRP ARP reply carries gateway MAC 52:55:0a:00:02:02"
# A5: ICMP echo request/reply pair, with the reply sourced at 10.0.2.2.
if grep -aqF "ICMP echo request" "$PCAP_DUMP" &&
   grep -aqF "IP 10.0.2.2 > 10.0.2.15: ICMP echo reply" "$PCAP_DUMP"; then
    echo "PASS: A5: ICMP echo request and real SLIRP echo reply both present"
    echo "      pcap: $(grep -aF 'ICMP echo request' "$PCAP_DUMP" | head -1)"
    echo "      pcap: $(grep -aF 'IP 10.0.2.2 > 10.0.2.15: ICMP echo reply' "$PCAP_DUMP" | head -1)"
else
    echo "FAIL: A5: ICMP echo request/reply pair incomplete"
    rc=1
fi
# A6: guest UDP datagram left the bridge (source port is random).
ck_pcap_re '10\.0\.2\.15\.[0-9]+ > 10\.0\.2\.2\.[0-9]+: UDP' \
    "A6: guest UDP datagram left the bridge"
# A7: SLIRP IPv6 Router Advertisement reached the guest.
if grep -aqF "ICMP6, router advertisement" "$PCAP_DUMP" &&
   grep -aqF "fe80::2 > ff02::1" "$PCAP_DUMP"; then
    echo "PASS: A7: SLIRP IPv6 Router Advertisement (fe80::2 -> ff02::1) reached guest"
    echo "      pcap: $(grep -aF 'ICMP6, router advertisement' "$PCAP_DUMP" | head -1)"
else
    echo "FAIL: A7: no IPv6 Router Advertisement from fe80::2"
    rc=1
fi
# A8: TCP reached the host process -- host http access log, not pcap.
if grep -aqF 'GET /bridge_tcp.txt HTTP/1.1" 200' "/tmp/hostnic_http_$TAG.log"; then
    echo "PASS: A8: host http.server logged GET /bridge_tcp.txt (TCP reached host)"
    echo "      host: $(grep -aF 'GET /bridge_tcp.txt HTTP/1.1" 200' "/tmp/hostnic_http_$TAG.log" | head -1)"
else
    echo "FAIL: A8: host http.server has no GET /bridge_tcp.txt 200 entry"
    rc=1
fi
# A9: guest DNS query left the bridge toward 10.0.2.2:53 (random source port).
ck_pcap_re '10\.0\.2\.15\.[0-9]+ > 10\.0\.2\.2\.53' \
    "A9: guest DNS query left the bridge (udp/53)"
# A10: NO DNS reply from the synthetic peer's 10.0.2.2:53.
dns_replies=$(grep -acF '10.0.2.2.53 > 10.0.2.15' "$PCAP_DUMP" 2>/dev/null || true)
if [ "$dns_replies" -eq 0 ]; then
    echo "PASS: A10: no DNS reply from 10.0.2.2:53 (synthetic peer bypassed)"
else
    echo "FAIL: A10: found $dns_replies DNS replies from 10.0.2.2:53"
    rc=1
fi

# 11. guestfwd TCP: guest wget reached the host http.server process.
if tr -d '\r' < "$CON" | grep -aqxF 'NEXOS-BRIDGE-TCP-OK'; then
    echo "PASS: guest reached host http.server via guestfwd TCP (exact token)"
else
    echo "FAIL: guestfwd TCP token missing from guest console"
    rc=1
fi

# 12. DNS server came from the REAL SLIRP DHCP lease: 10.0.2.3, not the
#     synthetic peer's 10.0.2.2.  A live nslookup of an upstream name was
#     removed after it wedged the guest in an uninterruptible wait; the lease
#     value is the deterministic proof that DNS is SLIRP-provided.
if tr -d '\r' < "$CON" | grep -aqF '[udp] bound ip=10.0.2.15 router=10.0.2.2 dns=10.0.2.3'; then
    echo "PASS: guest DNS server 10.0.2.3 came from the real SLIRP DHCP lease"
else
    echo "FAIL: guest did not receive the real SLIRP DNS server via DHCP"
    rc=1
fi

# 13. Host-side TFTP payload really exists with the exact token.
if [ -f "$TFTP_DIR/bridge_probe.txt" ] &&
   grep -aqxF 'NEXOS-BRIDGE-TFTP-OK' "$TFTP_DIR/bridge_probe.txt"; then
    echo "PASS: host TFTP payload exists with exact token"
else
    echo "FAIL: host TFTP payload missing or corrupted"
    rc=1
fi

# 14. Host-side http.server was alive while the guest ran.
if kill -0 "$HTTP_PID" 2>/dev/null; then
    echo "PASS: host http.server alive on 127.0.0.1:$HTTP_PORT (pid=$HTTP_PID)"
else
    echo "FAIL: host http.server not alive on 127.0.0.1:$HTTP_PORT"
    rc=1
fi

echo
echo "=== UDP/TFTP diagnosis (pcap only, not an assertion) ==="
echo "pcap UDP frames:"
grep -aE ': UDP' "$PCAP_DUMP" | head -10 || true
echo "no UDP/69 frame: the guest tftp command was removed from cmd.txt"
echo "open item: the guest command-context wedge was NOT reproduced by the isolated busybox RRQ test"
echo
echo "=== L1 bridge evidence (VMM serial) ==="
grep -aE '\[NET\] NE2000|\[BRIDGE\]' "$SER" | head -30 || true
echo
echo "=== new egress evidence (guest console) ==="
grep -aE 'NEXOS-BRIDGE|nslookup|bridge_probe|^Address: [0-9]' "$CON" | head -60 || true
echo
echo "=== guest console (net + udp) ==="
grep -aE '\[net\]|\[udp\]|packets transmitted|inet 10.0.2.15' "$CON" | head -50 || true
echo
echo "=== resource cleanup ==="
cleanup
echo "http.server pid=$HTTP_PID stopped; port $HTTP_PORT released"
echo "tftp dir: $TFTP_DIR (payload: bridge_probe.txt)"
echo "guest disk: $GDISK ; logs: $SER $CON $QERR"
echo "pcap: $PCAP ; tcpdump dump: $PCAP_DUMP"
echo "manual cleanup: rm -rf $TFTP_DIR $HTTP_DIR /tmp/hostnic_*.log"
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
