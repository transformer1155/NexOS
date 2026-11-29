#!/bin/bash
# ============================================================================
#  run_linux_guest_hostnic_phys_kvm.sh -- stage 18 physical-network acceptance
# ----------------------------------------------------------------------------
#  Opt-in path ① (research finding: build/lxstor/s18_tap_e2e.sh):
#
#    L2 Linux guest eth0 10.0.2.15/24
#      -> virtio-net-mmio @ 0xC0200200
#      -> NexOS L1 stage-17 NE2000 bridge (UNCHANGED source)
#      -> QEMU -netdev tap,ifname=tap0        <-- only change vs stage 17
#      -> WSL2 kernel tap0 10.0.2.2/24 + ip_forward + nft masquerade
#      -> WSL2 eth0 -> Windows HNS NAT -> physical network
#
#  The tap segment deliberately reuses SLIRP's old 10.0.2.0/24 so the guest's
#  static config in tools/lx/net.sh (10.0.2.15/24, default via 10.0.2.2) needs
#  NO change, and net.cpp / .attic64/kernel64.cpp stay untouched.
#
#  Evidence: QEMU filter-dump pcap on netdev n0 (L1/L2 boundary), a separate
#  tcpdump on WSL eth0 (physical side), the VMM serial and the guest console.
#  All files use the phys_ prefix so a concurrent ipv6-bridge run is isolated.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo -n chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1200}}"
TAG=1
VMM="build/lxstor/phys_vmm.img"
GDISK="build/lxstor/phys_guest_disk.img"
CMD="build/lxstor/phys_cmd.txt"
SER="/tmp/phys_ser_$TAG.log"
CON="/tmp/phys_con_$TAG.log"
QERR="/tmp/phys_qerr_$TAG.log"
PCAP="/tmp/phys_pcap_$TAG.pcap"
PCAP_DUMP="/tmp/phys_pcap_$TAG.txt"
ETH_PCAP="/tmp/phys_eth_$TAG.pcap"
ETH_DUMP="/tmp/phys_eth_$TAG.txt"
ETH_PIDFILE="/tmp/phys_eth_$TAG.pid"
ETH_LOG="/tmp/phys_tcpdump_$TAG.log"
NFT_TABLE=nexos18

TAP_CREATED=0
ETH_CAPTURE_STARTED=0

# --- resource cleanup: tap, nft, capture process.  Assertion artifacts stay. -
stop_eth_capture() {
    [ "$ETH_CAPTURE_STARTED" = "1" ] || return 0
    if [ -s "$ETH_PIDFILE" ]; then
        local p
        p=$(cat "$ETH_PIDFILE" 2>/dev/null)
        if [ -n "$p" ]; then
            sudo -n kill -TERM "$p" 2>/dev/null || true
            for _i in 1 2 3 4 5 6 7 8 9 10; do
                sudo -n sh -c "kill -0 $p" 2>/dev/null || break
                sleep 0.2
            done
            sudo -n sh -c "kill -KILL $p" 2>/dev/null || true
        fi
    fi
    ETH_CAPTURE_STARTED=0
    return 0
}

cleanup() {
    stop_eth_capture
    sudo -n nft delete table ip "$NFT_TABLE" 2>/dev/null || true
    if [ "$TAP_CREATED" = "1" ]; then
        sudo -n ip link del tap0 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

# --- 1. host-side tap + L3 forwarding ---------------------------------------
echo "=== [setup] tap0 10.0.2.2/24 + ip_forward + nft masquerade ==="
if ! ip link show tap0 >/dev/null 2>&1; then
    sudo -n ip tuntap add dev tap0 mode tap || { echo "FATAL: cannot create tap0"; exit 3; }
    TAP_CREATED=1
else
    echo "tap0 already exists; reusing it (will NOT be deleted at cleanup)"
fi
sudo -n ip addr add 10.0.2.2/24 dev tap0 2>/dev/null || true
sudo -n ip link set tap0 up || { echo "FATAL: cannot bring tap0 up"; exit 3; }
sudo -n sysctl -w net.ipv4.ip_forward=1
sudo -n nft delete table ip "$NFT_TABLE" 2>/dev/null || true
sudo -n nft -f - <<NFT || { echo "FATAL: cannot install nft rules"; exit 3; }
table ip $NFT_TABLE {
    chain post {
        type nat hook postrouting priority srcnat; policy accept;
        oifname "eth0" ip saddr 10.0.2.0/24 masquerade
    }
}
NFT
ip -br addr show tap0
sudo -n nft list table ip "$NFT_TABLE"

# --- 2. host-side physical-side capture (lives until the guest powers off) --
echo
echo "=== [setup] eth0 tcpdump: icmp host 8.8.8.8 ==="
# tcpdump drops privileges to the `tcpdump` user, so last run's pcap/pidfile
# may be owned by that user or by root.  Remove with sudo to keep this script
# re-runnable without manual cleanup.
sudo -n rm -f "$ETH_PCAP" "$ETH_PIDFILE" "$ETH_LOG" "$ETH_DUMP"
sudo -n sh -c "echo \$\$ > '$ETH_PIDFILE'; exec tcpdump -i eth0 -s 128 -w '$ETH_PCAP' 'icmp and host 8.8.8.8'" \
    >"$ETH_LOG" 2>&1 &
sleep 2
ETH_CAPTURE_STARTED=1
echo "eth0 tcpdump pid=$(cat "$ETH_PIDFILE" 2>/dev/null)"
TDPID=$(cat "$ETH_PIDFILE" 2>/dev/null)
if [ -z "$TDPID" ] || ! sudo -n sh -c "kill -0 $TDPID" 2>/dev/null; then
    echo "FATAL: eth0 tcpdump did not start"; cat "$ETH_LOG"; exit 4
fi

# --- 3. guest command table (local to this script; tools/lx/* untouched) ----
cat > "$CMD" <<'C1'
busybox sh /net.sh
busybox ping -c 3 -W 3 8.8.8.8
busybox ping -c 3 -W 3 1.1.1.1
poweroff
C1
cat "$CMD"

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$CMD" || exit 1
rm -f "$SER" "$CON" "$QERR" "$PCAP" "$PCAP_DUMP"

# --- 4. launch QEMU: tap backend, NO SLIRP tftp/guestfwd/hostfwd ------------
echo
echo "=== launching QEMU/KVM: NE2000 + TAP + 0x5026 bridge ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev tap,id=n0,ifname=tap0,script=no,downscript=no \
    -net nic,model=ne2k_isa,netdev=n0 \
    -object filter-dump,id=phys_pcap,netdev=n0,file="$PCAP" \
    -device loader,addr=0x5026,data=1,data-len=1 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" \
    -serial "file:$CON" >"$QERR" 2>&1
QEMU_RC=$?
echo "boot qemu rc=$QEMU_RC"

# The guest has powered off: now stop the eth0 capture and dump both pcaps.
stop_eth_capture
tcpdump -r "$PCAP" -nn -A > "$PCAP_DUMP" 2>/dev/null || true
sudo -n tcpdump -r "$ETH_PCAP" -nn > "$ETH_DUMP" 2>/dev/null || true

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }
ck_re() { if grep -aqE "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

echo
echo "=== serial-side assertions ==="
# S1: L1 NE2000 really came up.
ck "$SER" "[NET] NE2000 initialized, MAC=" \
    "S1: L1 NE2000 initialized (VMM serial)"

# S2: bridge enabled exactly once.
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: S2: bridge enabled exactly once (count=1)"
else
    echo "FAIL: S2: bridge enabled count=${enabled:-0} (expected exactly 1)"
    rc=1
fi

# S3/S4: parse real integers, not mere prefix presence.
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
    "S3: guest frames reached the L1 NIC (bridge tx > 0)"
ck_count "$SER" '\[BRIDGE\] rx=[0-9]+' \
    "S4: tap frames were injected into the guest (bridge rx > 0)"
ck_re "$SER" '\[BRIDGE\] stats tx=[0-9]+ rx=[0-9]+' \
    "S5: bridge aggregate stats line present"

echo
echo "=== P1-P6 assertions ==="
# P1: pcap has both directions of the REAL internet ICMP exchange.
preqs=$(grep -acF 'IP 10.0.2.15 > 8.8.8.8: ICMP echo request' "$PCAP_DUMP" 2>/dev/null || true)
preps=$(grep -acF 'IP 8.8.8.8 > 10.0.2.15: ICMP echo reply' "$PCAP_DUMP" 2>/dev/null || true)
if [ "${preqs:-0}" -ge 1 ] && [ "${preps:-0}" -ge 1 ]; then
    echo "PASS: P1: guest<->8.8.8.8 ICMP request/reply pair in pcap (req=$preqs reply=$preps)"
    echo "      pcap: $(grep -aF 'IP 10.0.2.15 > 8.8.8.8: ICMP echo request' "$PCAP_DUMP" | head -1)"
    echo "      pcap: $(grep -aF 'IP 8.8.8.8 > 10.0.2.15: ICMP echo reply' "$PCAP_DUMP" | head -1)"
else
    echo "FAIL: P1: ICMP request/reply pair incomplete (req=${preqs:-0} reply=${preps:-0})"
    rc=1
fi

# P2: guest console reports 3/3 for the 8.8.8.8 ping specifically (not only
#     the /net.sh gateway ping).  Isolate the block after that command.
p2=$(awk '
    /busybox ping -c 3 -W 3 8\.8\.8\.8/ { inblock=1; next }
    inblock && /^nxsh>/ { inblock=0 }
    inblock && /3 packets transmitted, 3 packets received/ { found=1 }
    END { print found+0 }
' "$CON" 2>/dev/null)
if [ "$p2" = "1" ]; then
    echo "PASS: P2: guest 8.8.8.8 ping 3/3 in guest console"
    awk '/busybox ping -c 3 -W 3 8\.8\.8\.8/{f=1} f{print} /3 packets transmitted, 3 packets received/ && f{exit}' "$CON" | tail -8
else
    echo "FAIL: P2: guest 8.8.8.8 ping 3/3 missing from guest console"
    rc=1
fi

# P3: the gateway MAC must NOT be SLIRP's 52:55:0a:00:02:02.
GW_MAC=$(grep -aE '10\.0\.2\.2 dev eth0 lladdr' "$CON" 2>/dev/null \
         | head -1 | sed -nE 's/.*lladdr[[:space:]]+([0-9a-fA-F:]+).*/\1/p')
if [ -z "$GW_MAC" ]; then
    echo "FAIL: P3: no gateway MAC in guest ARP table"
    rc=1
elif echo "$GW_MAC" | grep -aqiF '52:55:0a:00:02:02'; then
    echo "FAIL: P3: gateway MAC is SLIRP's 52:55:0a:00:02:02 (old backend)"
    rc=1
else
    echo "PASS: P3: gateway MAC $GW_MAC is not SLIRP's 52:55:0a:00:02:02"
fi

# P4: guest ARP table holds a concrete tap0 MAC (well-formed unicast address).
if [ -n "$GW_MAC" ] && echo "$GW_MAC" | grep -aqE '^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$'; then
    echo "PASS: P4: guest ARP shows tap0 MAC $GW_MAC"
    echo "      guest: $(grep -aE '10\.0\.2\.2 dev eth0 lladdr' "$CON" | head -1)"
else
    echo "FAIL: P4: guest ARP has no well-formed tap0 MAC (got '${GW_MAC:-none}')"
    rc=1
fi

# P5: independent physical-side capture on eth0: non-empty AND both directions.
ETH_SIZE=$(stat -c %s "$ETH_PCAP" 2>/dev/null || echo 0)
if [ "${ETH_SIZE:-0}" -le 24 ]; then
    echo "FAIL: P5: eth0 pcap empty or header-only (size=${ETH_SIZE:-0})"
    echo "      tcpdump log: $(cat "$ETH_LOG" 2>/dev/null)"
    rc=1
else
    ethreq=$(grep -acE '> 8\.8\.8\.8: ICMP echo request' "$ETH_DUMP" 2>/dev/null || true)
    ethrep=$(grep -acE '8\.8\.8\.8 > .*: ICMP echo reply' "$ETH_DUMP" 2>/dev/null || true)
    if [ "${ethreq:-0}" -ge 1 ] && [ "${ethrep:-0}" -ge 1 ]; then
        echo "PASS: P5: eth0 pcap non-empty (size=$ETH_SIZE) with request/reply (req=$ethreq reply=$ethrep)"
        echo "      eth0: $(grep -aE '> 8\.8\.8\.8: ICMP echo request' "$ETH_DUMP" | head -1)"
        echo "      eth0: $(grep -aE '8\.8\.8\.8 > .*: ICMP echo reply' "$ETH_DUMP" | head -1)"
    else
        echo "FAIL: P5: eth0 pcap lacks a request/reply pair (req=${ethreq:-0} reply=${ethrep:-0}, size=$ETH_SIZE)"
        rc=1
    fi
fi

# P6: synthetic peer DNS never answers.
dns_replies=$(grep -acF '10.0.2.2.53 > 10.0.2.15' "$PCAP_DUMP" 2>/dev/null || true)
if [ "${dns_replies:-0}" -eq 0 ]; then
    echo "PASS: P6: no DNS reply from 10.0.2.2:53 (synthetic peer bypassed)"
else
    echo "FAIL: P6: found $dns_replies DNS replies from 10.0.2.2:53"
    rc=1
fi

echo
echo "=== evidence excerpts ==="
echo "--- VMM serial ---"
grep -aE '\[NET\] NE2000|\[BRIDGE\]' "$SER" | head -25 || true
echo "--- guest console (net + pings) ---"
grep -aE '\[net\]|PING |packets transmitted|bytes from|inet 10\.0\.2\.15|lladdr' "$CON" | head -45 || true
echo "--- netdev pcap ---"
grep -aE '8\.8\.8\.8|1\.1\.1\.1|ARP, Reply 10\.0\.2\.2' "$PCAP_DUMP" | head -20 || true
echo "--- eth0 pcap ---"
head -20 "$ETH_DUMP" 2>/dev/null || true
echo "--- qemu stderr ---"
tail -8 "$QERR" 2>/dev/null || true

echo
echo "=== resource cleanup ==="
cleanup
echo "tap0 removed (created=$TAP_CREATED); nft table $NFT_TABLE deleted"
echo "eth0 tcpdump stopped (pidfile=$ETH_PIDFILE)"
echo "artifacts: $VMM $GDISK $SER $CON $QERR"
echo "pcaps: $PCAP / $PCAP_DUMP ; $ETH_PCAP / $ETH_DUMP"
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
