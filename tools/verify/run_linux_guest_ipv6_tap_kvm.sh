#!/bin/bash
# ============================================================================
#  run_linux_guest_ipv6_tap_kvm.sh -- stage 19C acceptance
# ----------------------------------------------------------------------------
#  Proves the L2 Linux guest's IPv6 traffic can leave through QEMU -netdev tap.
#  This fills the gap between stage 18A (IPv6 but only SLIRP/RA) and stage 18B
#  (tap/physical network but only IPv4).
#
#  Chain under test (NexOS source is COMPLETELY UNCHANGED):
#    L2 Linux guest eth0 (static IPv6 fd00:19:6::2/64)
#      -> virtio-net-mmio -> NexOS L1 transparent bridge (loader 0x5026=1)
#      -> NE2000 ISA -> QEMU -netdev tap,ifname=tap0
#      -> WSL2 tap0 fd00:19:6::1/64 (+ link-local fe80::19:6:1)
#      -> [only if WSL has a real IPv6 default route] nft NAT66 -> eth0
#
#  IMPORTANT HONESTY RULE:
#    tap has no SLIRP Router Advertisement, so the guest is configured with a
#    STATIC address.  If WSL itself has NO IPv6 egress (no global addr on eth0
#    and no IPv6 default route), this script performs a LINK-LOCAL / ON-SEGMENT
#    acceptance and explicitly reports "未出物理网络".  It never presents an
#    on-segment result as physical egress.
#
#  All artifacts use the s19v6tap_ prefix; tools/lx/* and every existing
#  script/driver are left untouched.  No `busybox sleep` in the guest command
#  table (it burns the VMM's 10002 timer-interrupt budget).
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo -n chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1200}}"
TAG=1

VMM="build/lxstor/s19v6tap_vmm.img"
GDISK="build/lxstor/s19v6tap_guest_disk.img"
CMD="build/lxstor/s19v6tap_cmd.txt"
SER="/tmp/s19v6tap_ser_$TAG.log"
CON="/tmp/s19v6tap_con_$TAG.log"
QERR="/tmp/s19v6tap_qerr_$TAG.log"
PCAP="/tmp/s19v6tap_pcap_$TAG.pcap"
PCAP_DUMP="/tmp/s19v6tap_pcap_$TAG.txt"
ETH_PCAP="/tmp/s19v6tap_eth_$TAG.pcap"
ETH_DUMP="/tmp/s19v6tap_eth_$TAG.txt"
ETH_PIDFILE="/tmp/s19v6tap_eth_$TAG.pid"
ETH_LOG="/tmp/s19v6tap_tcpdump_$TAG.log"
PROBE="/tmp/s19v6tap_ipv6_probe_$TAG.txt"

NFT_TABLE=nexos19v6
ULA_PREFIX="fd00:19:6::/64"
TAP_ULA="fd00:19:6::1"
GUEST_ULA="fd00:19:6::2"
TAP_LL="fe80::19:6:1"
PUBLIC_V6="2001:4860:4860::8888"

TAP_CREATED=0
ETH_CAPTURE_STARTED=0
IPV6_EGRESS=0
PING_TARGET="$TAP_ULA"
SCOPE_NOTE="段内验证（未出物理网络）"

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }
[ -f build/os_v2.img ] || { echo "FATAL: no VMM image"; exit 2; }

# --- resource cleanup: eth capture, nft6, tap.  Assertion artifacts stay. ----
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
    sudo -n nft delete table ip6 "$NFT_TABLE" 2>/dev/null || true
    if [ "$TAP_CREATED" = "1" ]; then
        sudo -n ip link del tap0 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# --- 1. probe WSL IPv6 egress capability (recorded verbatim) ----------------
echo "=== [setup] WSL IPv6 egress probe ==="
{
    echo "DATE: $(date)"
    echo "--- ip -6 route ---"; ip -6 route 2>&1
    echo "--- ip -6 addr show dev eth0 ---"; ip -6 addr show dev eth0 2>&1
    echo "--- ip -6 route show default ---"; ip -6 route show default 2>&1
    echo "--- ping6 $PUBLIC_V6 ---"; ping6 -c 2 -W 3 "$PUBLIC_V6" 2>&1 || echo "PING6_PUBLIC_FAILED"
} > "$PROBE" 2>&1
cat "$PROBE"

EGRESS_ADDR=$(ip -6 addr show dev eth0 scope global 2>/dev/null \
              | sed -nE 's/.*inet6[[:space:]]+([0-9a-fA-F:]+).*/\1/p' | head -1)
if [ -n "$EGRESS_ADDR" ] && ip -6 route show default 2>/dev/null | grep -q '^default '; then
    IPV6_EGRESS=1
    PING_TARGET="$PUBLIC_V6"
    SCOPE_NOTE="出物理网络（NAT66 -> eth0）"
    echo "WSL IPv6 EGRESS: YES (global=$EGRESS_ADDR); target=$PING_TARGET"
else
    IPV6_EGRESS=0
    PING_TARGET="$TAP_ULA"
    SCOPE_NOTE="段内验证（未出物理网络）"
    echo "WSL IPv6 EGRESS: NO; falling back to ON-SEGMENT target=$PING_TARGET"
    echo "NOTE: 本环境 eth0 只有 link-local 地址且无 IPv6 默认路由，guest 无法出物理网络。"
fi

# --- 2. host-side tap0 with IPv6 + optional NAT66 ---------------------------
echo
echo "=== [setup] tap0 IPv6 ($TAP_ULA/64, $TAP_LL/64) ==="
if ! ip link show tap0 >/dev/null 2>&1; then
    sudo -n ip tuntap add dev tap0 mode tap || { echo "FATAL: cannot create tap0"; exit 3; }
    TAP_CREATED=1
else
    echo "tap0 already exists; reusing it (will NOT be deleted at cleanup)"
fi
sudo -n ip addr add 10.0.2.2/24 dev tap0 2>/dev/null || true
sudo -n ip -6 addr add "$TAP_ULA/64" dev tap0 2>/dev/null || true
sudo -n ip -6 addr add "$TAP_LL/64" dev tap0 2>/dev/null || true
# Suppress host-originated RS/MLD on tap0: every such frame is bridged into
# the guest and consumes its scarce timer budget (VMM caps at 10001 acks).
sudo -n sysctl -w net.ipv6.conf.tap0.accept_ra=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.autoconf=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.router_solicitations=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.dad_transmits=0 >/dev/null 2>&1 || true
sudo -n ip link set tap0 up || { echo "FATAL: cannot bring tap0 up"; exit 3; }
sudo -n ip -6 route add "$ULA_PREFIX" dev tap0 2>/dev/null || true
TAPMAC=$(cat /sys/class/net/tap0/address 2>/dev/null || true)
echo "tap0 MAC=$TAPMAC"
ip -br addr show tap0
ip -6 route show dev tap0

if [ "$IPV6_EGRESS" = "1" ]; then
    sudo -n sysctl -w net.ipv6.conf.all.forwarding=1
    sudo -n sysctl -w net.ipv6.conf.default.forwarding=1
    sudo -n nft delete table ip6 "$NFT_TABLE" 2>/dev/null || true
    sudo -n nft -f - <<NFT || { echo "FATAL: cannot install nft ip6 rules"; exit 3; }
table ip6 $NFT_TABLE {
    chain post {
        type nat hook postrouting priority srcnat; policy accept;
        oifname "eth0" ip6 saddr fd00:19:6::/64 masquerade
    }
}
NFT
    sudo -n nft list table ip6 "$NFT_TABLE"
else
    echo "nft ip6 NAT66 skipped (no IPv6 egress on WSL)"
fi

# --- 3. physical-side capture on eth0 (IPv6 only) ---------------------------
echo
echo "=== [setup] eth0 tcpdump: ip6 ==="
sudo -n rm -f "$ETH_PCAP" "$ETH_PIDFILE" "$ETH_LOG" "$ETH_DUMP"
sudo -n sh -c "echo \$\$ > '$ETH_PIDFILE'; exec tcpdump -i eth0 -s 128 -w '$ETH_PCAP' 'ip6'" \
    >"$ETH_LOG" 2>&1 &
sleep 2
ETH_CAPTURE_STARTED=1
TDPID=$(cat "$ETH_PIDFILE" 2>/dev/null)
echo "eth0 tcpdump pid=$TDPID"
if [ -z "$TDPID" ] || ! sudo -n sh -c "kill -0 $TDPID" 2>/dev/null; then
    echo "FATAL: eth0 tcpdump did not start"; cat "$ETH_LOG"; exit 4
fi

# --- 4. guest command table (local heredoc; tools/lx/* untouched) -----------
# Static IPv6 (tap has no RA).  ND resolves tap0's link-layer address on the
# wire (verified: this BusyBox `ip neigh` supports only show/flush, no add).
# Keep the table minimal: the VMM stops the guest at 10001 acknowledged timer
# IRQs; avoid `ip -6 addr show` and any `busybox sleep`.
cat > "$CMD" <<EOF
busybox sh /net.sh
busybox ip -6 addr add $GUEST_ULA/64 dev eth0
busybox ip -6 route add default via $TAP_ULA
busybox ping6 -c 3 -W 2 $PING_TARGET
poweroff
EOF
CBYTES=$(wc -c < "$CMD")
if [ "$CBYTES" -gt 504 ]; then echo "FATAL: guest command block $CBYTES > 504"; exit 2; fi
echo "guest command block: $CBYTES bytes"
cat "$CMD"

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$CMD" || exit 1
rm -f "$SER" "$CON" "$QERR" "$PCAP" "$PCAP_DUMP"

# --- 5. launch QEMU: tap backend, NO SLIRP tftp/hostfwd, 0x5026 bridge ------
echo
echo "=== launching QEMU/KVM: NE2000 + TAP + 0x5026 bridge + filter-dump ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev tap,id=n0,ifname=tap0,script=no,downscript=no \
    -net nic,model=ne2k_isa,netdev=n0 \
    -object filter-dump,id=s19v6tap_pcap,netdev=n0,file="$PCAP" \
    -device loader,addr=0x5026,data=1,data-len=1 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" \
    -serial "file:$CON" >"$QERR" 2>&1
QEMU_RC=$?
echo "boot qemu rc=$QEMU_RC"

stop_eth_capture
tcpdump -r "$PCAP" -nn -vvv > "$PCAP_DUMP" 2>/dev/null || true
sudo -n tcpdump -r "$ETH_PCAP" -nn > "$ETH_DUMP" 2>/dev/null || true

rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }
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
ck_pair() {
    local f="$1" a="$2" b="$3" desc="$4"
    if grep -aqF "$a" "$f" && grep -aqF "$b" "$f"; then
        echo "PASS: $desc"
        echo "      pcap: $(grep -aF "$a" "$f" | head -1)"
        echo "      pcap: $(grep -aF "$b" "$f" | head -1)"
    else
        echo "FAIL: $desc (need both '$a' and '$b')"
        rc=1
    fi
}

echo
echo "=== SCOPE: $SCOPE_NOTE ==="
if grep -aqF 'guest acknowledged 10001 timer interrupts; stopping the run' "$SER"; then
    echo "DIAGNOSTIC: VMM timer budget exhausted before guest finished;"
    echo "            ping6 result may be truncated. See [LX] lines in $SER"
fi
echo "=== VMM serial / bridge assertions ==="
ck "$SER" "[NET] NE2000 initialized, MAC=" \
   "S1: L1 NE2000 initialized"
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: S2: bridge enabled exactly once (count=1)"
else
    echo "FAIL: S2: bridge enabled count=${enabled:-0} (expected exactly 1)"
    rc=1
fi
ck_count "$SER" '\[BRIDGE\] tx=[0-9]+' "S3: guest frames reached the L1 NIC (tx > 0)"
ck_count "$SER" '\[BRIDGE\] rx=[0-9]+' "S4: tap frames were injected into the guest (rx > 0)"

echo
echo "=== guest console / IPv6 assertions ==="
ck "$CON" "[net] net ready" "G1: IPv4 bring-up via /net.sh completed"
ck "$CON" "ip -6 addr add $GUEST_ULA/64 dev eth0" \
   "G2: guest executed static IPv6 configuration"
# Packet-level proof the guest really owns the address (no `ip -6 addr show`
# in the table -- it costs virtual-keyboard time and the VMM timer budget).
if grep -aqF "$GUEST_ULA > $TAP_ULA" "$PCAP_DUMP"; then
    echo "PASS: G3: guest sourced ICMPv6 from static $GUEST_ULA"
    echo "      pcap: $(grep -aF "$GUEST_ULA > $TAP_ULA" "$PCAP_DUMP" | head -1)"
else
    echo "FAIL: G3: no ICMPv6 sourced from $GUEST_ULA in netdev pcap"
    rc=1
fi
ck "$CON" "PING $PING_TARGET" "G4: guest actually ran ping6 $PING_TARGET"
# Isolate the ping6 block so /net.sh's IPv4 3/3 cannot satisfy this assertion.
g5=$(awk -v t="busybox ping6 -c 3 -W 2 $PING_TARGET" '
    index($0,t) { inblock=1; next }
    inblock && /^nxsh>/ { inblock=0 }
    inblock && /3 packets transmitted, 3 packets received/ { found=1 }
    END { print found+0 }
' "$CON" 2>/dev/null)
if [ "$g5" = "1" ]; then
    echo "PASS: G5: guest ping6 to $PING_TARGET reported 3/3"
    awk -v t="busybox ping6 -c 3 -W 2 $PING_TARGET" \
        'index($0,t){f=1} f{print} /3 packets transmitted, 3 packets received/ && f{exit}' \
        "$CON" | tail -8
else
    echo "FAIL: G5: guest ping6 3/3 missing from guest console"
    rc=1
fi

echo
echo "=== netdev pcap assertions (L1/L2 <-> tap boundary) ==="
ck_pair "$PCAP_DUMP" "ICMP6, echo request" "$GUEST_ULA > $TAP_ULA" \
        "P1: guest ICMPv6 echo request reached tap netdev"
ck_pair "$PCAP_DUMP" "ICMP6, echo reply" "$TAP_ULA > $GUEST_ULA" \
        "P2: tap ICMPv6 echo reply reached guest"
echo "      echo-reply: $(grep -aF 'ICMP6, echo reply' "$PCAP_DUMP" | head -1)"
# Reverse assertion: this run must NOT be SLIRP (fe80::2 RA / fec0 SLAAC path).
if grep -aqF 'router advertisement' "$PCAP_DUMP"; then
    echo "FAIL: P3: SLIRP-style Router Advertisement present (wrong backend)"
    rc=1
else
    echo "PASS: P3: no SLIRP Router Advertisement (tap backend confirmed)"
fi

echo
echo "=== physical-side eth0 assertions ($SCOPE_NOTE) ==="
ETH_SIZE=$(stat -c %s "$ETH_PCAP" 2>/dev/null || echo 0)
if [ "$IPV6_EGRESS" = "1" ]; then
    if [ "${ETH_SIZE:-0}" -le 24 ]; then
        echo "FAIL: P4: eth0 pcap empty or header-only (size=${ETH_SIZE:-0})"
        echo "      tcpdump log: $(cat "$ETH_LOG" 2>/dev/null)"
        rc=1
    else
        ethv6=$(grep -acF "$ULA_PREFIX" "$ETH_DUMP" 2>/dev/null || true)
        if grep -aqE 'IP6|ICMP6' "$ETH_DUMP"; then
            echo "PASS: P4: eth0 pcap has IPv6 traffic (size=$ETH_SIZE)"
            echo "      eth0: $(grep -aE 'IP6|ICMP6' "$ETH_DUMP" | head -1)"
        else
            echo "FAIL: P4: eth0 pcap has no IPv6 packets (size=$ETH_SIZE)"
            rc=1
        fi
    fi
else
    ula_on_eth=$(grep -acF "fd00:19:6" "$ETH_DUMP" 2>/dev/null || true)
    if [ "${ula_on_eth:-0}" -eq 0 ]; then
        echo "PASS: P4: 本次 IPv6 流量未出现在物理侧 eth0 (size=${ETH_SIZE:-0}, ULA hits=0)"
        echo "      NOTE: 未出物理网络（段内验证）：guest <-> tap0 $TAP_ULA"
    else
        echo "FAIL: P4: ULA prefix unexpectedly seen on eth0 (hits=$ula_on_eth)"
        rc=1
    fi
fi

echo
echo "=== evidence excerpts ==="
echo "--- VMM serial ---"
grep -aE '\[NET\] NE2000|\[BRIDGE\]' "$SER" | head -25 || true
echo "--- guest console (IPv6 / ping6) ---"
tr -d '\r' < "$CON" | grep -aE '\[net\]|inet6|fd00:19:6|PING |packets transmitted|bytes from|neigh' | head -45 || true
echo "--- netdev pcap (ICMPv6) ---"
grep -aE 'ICMP6|IP6' "$PCAP_DUMP" | head -20 || true
echo "--- eth0 pcap ---"
head -20 "$ETH_DUMP" 2>/dev/null || true
echo "--- qemu stderr ---"
tail -8 "$QERR" 2>/dev/null || true

echo
echo "=== resource cleanup ==="
cleanup
echo "tap0 removed (created=$TAP_CREATED); nft ip6 table $NFT_TABLE deleted"
echo "artifacts: $VMM $GDISK $SER $CON $QERR $PROBE"
echo "pcaps: $PCAP / $PCAP_DUMP ; $ETH_PCAP / $ETH_DUMP"
echo
echo "=== FINAL VERDICT: $SCOPE_NOTE ==="
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
