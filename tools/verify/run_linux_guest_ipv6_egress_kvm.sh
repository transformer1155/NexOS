#!/bin/bash
# ============================================================================
#  run_linux_guest_ipv6_egress_kvm.sh -- stage 20C acceptance (REAL EGRESS)
# ----------------------------------------------------------------------------
#  Upgrades stage 19C's on-segment IPv6 validation to true physical egress.
#
#  Chain under test (NexOS source is COMPLETELY UNCHANGED):
#    L2 Linux guest eth0 (static IPv6 fd00:19:6::2/64)
#      -> virtio-net-mmio -> NexOS L1 transparent bridge (loader 0x5026=1)
#      -> NE2000 ISA -> QEMU -netdev tap,ifname=tap0
#      -> WSL2 tap0 fd00:19:6::1/64
#      -> WSL2 kernel IPv6 forward + nft NAT66 (fd00:19:6::/64 -> WSL_V6_ADDR)
#      -> WSL2 eth0 (fd00:6868:6868::...) default via Windows vEthernet LL
#      -> Windows vEthernet (WSL) IPv6 forwarding -> WLAN IPv6 forwarding
#      -> Windows ::/0 via upstream router (upstream NAT66)
#      -> 2001:4860:4860::8888 (public IPv6, NOT on any local segment)
#
#  HONESTY RULE (STRICT):
#    There is NO on-segment fallback in this script.  If any prerequisite is
#    missing the script FAILS with "未出机" and ACCEPTANCE_RC=1.  A successful
#    ping6 to a PUBLIC address that is not on any local link is itself proof
#    of egress; the WSL eth0 boundary capture is corroborating evidence.
#    On-segment success (guest <-> tap0 fd00:19:6::1) can NEVER pass here.
#
#  Usage:
#    run_linux_guest_ipv6_egress_kvm.sh [--preflight-only] [KERNEL] [TIMEOUT]
#    --preflight-only : set up WSL forwarding, verify WSL self ping6 to the
#                       public target, then clean up.  Does NOT run QEMU.
#                       Useful for validating the host forwarding chain safely.
#
#  Environment overrides:
#    WSL_V6_ADDR   : WSL eth0 global IPv6 used as NAT66 source
#                    (default fd00:6868:6868:0:20:6::1).
#    ENABLE_HOST_PKTMON=1 : best-effort pktmon capture on Windows WLAN.
#
#  All artifacts use the s20v6eg_ prefix; tools/lx/* and every existing
#  script/driver are left untouched.  No `busybox sleep` in the guest command
#  table (it burns the VMM's 10002 timer-interrupt budget).
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo -n chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

PREFLIGHT_ONLY=0
if [ "${1:-}" = "--preflight-only" ]; then PREFLIGHT_ONLY=1; shift; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1200}}"
TAG=1

VMM="build/lxstor/s20v6eg_vmm.img"
GDISK="build/lxstor/s20v6eg_guest_disk.img"
CMD="build/lxstor/s20v6eg_cmd.txt"
SER="/tmp/s20v6eg_ser_$TAG.log"
CON="/tmp/s20v6eg_con_$TAG.log"
QERR="/tmp/s20v6eg_qerr_$TAG.log"
PCAP="/tmp/s20v6eg_pcap_$TAG.pcap"
PCAP_DUMP="/tmp/s20v6eg_pcap_$TAG.txt"
ETH_PCAP="/tmp/s20v6eg_eth_$TAG.pcap"
ETH_DUMP="/tmp/s20v6eg_eth_$TAG.txt"
ETH_PIDFILE="/tmp/s20v6eg_eth_$TAG.pid"
ETH_LOG="/tmp/s20v6eg_tcpdump_$TAG.log"
PROBE="/tmp/s20v6eg_probe_$TAG.txt"
WSELF="/tmp/s20v6eg_wsl_self_$TAG.txt"
PKTMON_LOG="/tmp/s20v6eg_pktmon_$TAG.log"
PKTMON_ETL_WIN='C:\Users\Public\s20v6eg_wlan.etl'
PKTMON_PCAP_WIN='C:\Users\Public\s20v6eg_wlan.pcap'
PKTMON_PCAP="/tmp/s20v6eg_wlan_$TAG.pcap"

NFT_TABLE=nexos20v6eg
ULA_PREFIX="fd00:19:6::/64"
TAP_ULA="fd00:19:6::1"
TAP_LL="fe80::19:6:1"
GUEST_ULA="fd00:19:6::2"
PUBLIC_V6="2001:4860:4860::8888"
WSL_V6_ADDR="${WSL_V6_ADDR:-fd00:6868:6868:0:20:6::1}"
VETH_NAME="vEthernet (WSL (Hyper-V firewall))"
WLAN_NAME="WLAN"

TAP_CREATED=0
ETH_CAPTURE_STARTED=0
ADDR_ADDED=0
ROUTE_ADDED=0
PKTMON_STARTED=0
VETH_LL=""

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }
[ -f build/os_v2.img ] || { echo "FATAL: no VMM image"; exit 2; }

# --- helpers --------------------------------------------------------------
normalize_v6() {
    python3 -c 'import ipaddress,sys; print(ipaddress.IPv6Address(sys.argv[1]).compressed)' "$1" 2>/dev/null
}

discover_veth_ll() {
    # Read-only: query the Windows vEthernet (WSL) adapter's link-local addr.
    local ll
    ll=$(netsh.exe interface ipv6 show addresses "$VETH_NAME" 2>/dev/null \
         | tr -d '\r' | grep -oE 'fe80::[0-9a-fA-F:]+' | sort -u | head -1)
    [ -n "$ll" ] && echo "$ll"
}

host_iface_forwarding() {
    # $1 = Windows interface name; prints enabled|disabled|unknown
    local iface="$1" v
    v=$(netsh.exe interface ipv6 show interface "$iface" 2>/dev/null \
        | tr -d '\r' | grep -iE '^[[:space:]]*Forwarding' \
        | grep -oiE 'enabled|disabled' | head -1)
    case "$v" in enabled|disabled) echo "$v";; *) echo unknown;; esac
}

host_has_return_route() {
    # True iff Windows has a /128 route for WSL_V6_ADDR via VETH_NAME.
    netsh.exe interface ipv6 show route 2>/dev/null | tr -d '\r' \
    | python3 -c '
import sys, ipaddress
target = ipaddress.IPv6Address(sys.argv[1])
veth   = sys.argv[2]
ok = 0
for line in sys.stdin:
    p = line.split()
    if len(p) < 5 or "/" not in p[3]:
        continue
    addr, plen = p[3].split("/", 1)
    if plen != "128":
        continue
    try:
        if ipaddress.IPv6Address(addr) != target:
            continue
    except ValueError:
        continue
    if veth in " ".join(p[5:]):
        ok = 1
print(ok)
' "$WSL_V6_ADDR" "$VETH_NAME" 2>/dev/null
}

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

stop_pktmon() {
    [ "$PKTMON_STARTED" = "1" ] || return 0
    pktmon.exe stop >/dev/null 2>&1 || true
    pktmon.exe reset >/dev/null 2>&1 || true
    PKTMON_STARTED=0
}

cleanup() {
    stop_eth_capture
    stop_pktmon
    sudo -n nft delete table ip6 "$NFT_TABLE" 2>/dev/null || true
    [ "$ROUTE_ADDED" = "1" ] && sudo -n ip -6 route del default via "$VETH_LL" dev eth0 2>/dev/null || true
    [ "$ADDR_ADDED" = "1" ] && sudo -n ip -6 addr del "$WSL_V6_ADDR/64" dev eth0 2>/dev/null || true
    if [ "$TAP_CREATED" = "1" ]; then
        sudo -n ip link del tap0 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

fail() {
    # $1 = short tag, $2 = human-readable Chinese reason
    echo
    echo "======================================================================"
    echo "未出机 / NOT EGRESS: $1"
    echo "$2"
    echo "======================================================================"
    echo "FINAL VERDICT: 未出物理网络（严格断言未满足）"
    echo "ACCEPTANCE_RC=1"
    exit 1
}

# --- 1. host prerequisite check (read-only, via WSL interop) ---------------
echo "=== [preflight] Windows host IPv6 forwarding prerequisites ==="
{
    echo "DATE: $(date)"
    echo "WSL_V6_ADDR=$WSL_V6_ADDR"
    echo "VETH_NAME=$VETH_NAME"
    echo "--- vEthernet IPv6 forwarding ---"
    netsh.exe interface ipv6 show interface "$VETH_NAME" 2>&1 | tr -d '\r' | grep -iE 'Forwarding|State|Advertising'
    echo "--- WLAN IPv6 forwarding ---"
    netsh.exe interface ipv6 show interface "$WLAN_NAME" 2>&1 | tr -d '\r' | grep -iE 'Forwarding|State|Advertising'
    echo "--- vEthernet link-local addrs ---"
    netsh.exe interface ipv6 show addresses "$VETH_NAME" 2>&1 | tr -d '\r' | grep -oE 'fe80::[0-9a-fA-F:]+' | sort -u
    echo "--- /128 return route ---"
    netsh.exe interface ipv6 show route 2>&1 | tr -d '\r' | grep -F "${WSL_V6_ADDR}" || echo "(none)"
    echo "--- WSL IPv6 status ---"
    ip -6 route 2>&1
    echo "--- WSL eth0 global addrs ---"
    ip -6 addr show dev eth0 scope global 2>&1
} > "$PROBE" 2>&1
cat "$PROBE"

VETH_LL=$(discover_veth_ll)
[ -n "$VETH_LL" ] || fail "HOST_VETH_LL_UNKNOWN" \
    "无法从 WSL 发现 Windows vEthernet 的 IPv6 链路本地地址；请检查 WSL interop(netsh.exe) 是否可用。"

vf=$(host_iface_forwarding "$VETH_NAME")
wf=$(host_iface_forwarding "$WLAN_NAME")
echo "vEthernet forwarding=$vf ; WLAN forwarding=$wf"
[ "$vf" = "enabled" ] || fail "HOST_VETH_FORWARDING_OFF" \
    "Windows vEthernet (WSL) IPv6 forwarding 未启用。需 team-lead 批准并执行：netsh interface ipv6 set interface \"$VETH_NAME\" forwarding=enabled"
[ "$wf" = "enabled" ] || fail "HOST_WLAN_FORWARDING_OFF" \
    "Windows WLAN IPv6 forwarding 未启用。需 team-lead 批准并执行：netsh interface ipv6 set interface \"$WLAN_NAME\" forwarding=enabled"

rr=$(host_has_return_route)
echo "Windows /128 return route for $WSL_V6_ADDR via vEthernet: $rr"
[ "$rr" = "1" ] || fail "HOST_RETURN_ROUTE_MISSING" \
    "Windows 缺少回程路由。需 team-lead 批准并执行：netsh interface ipv6 add route $WSL_V6_ADDR/128 \"$VETH_NAME\""

echo "Host prerequisites: OK (vEthernet LL=$VETH_LL)"

# --- 2. WSL-side IPv6 forwarding setup ------------------------------------
echo
echo "=== [setup] WSL IPv6 forwarding + NAT66 ==="
sudo -n sysctl -w net.ipv6.conf.all.forwarding=1 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.default.forwarding=1 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.eth0.forwarding=1 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.forwarding=1 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.eth0.accept_ra=0 >/dev/null 2>&1 || true

if ! ip -6 addr show dev eth0 | grep -qiF "$WSL_V6_ADDR"; then
    sudo -n ip -6 addr add "$WSL_V6_ADDR/64" dev eth0 || fail "WSL_ADDR_ADD_FAILED" \
        "无法在 WSL eth0 添加 $WSL_V6_ADDR/64。"
    ADDR_ADDED=1
fi
if ! ip -6 route show default 2>/dev/null | grep -q '^default '; then
    sudo -n ip -6 route add default via "$VETH_LL" dev eth0 || fail "WSL_ROUTE_ADD_FAILED" \
        "无法添加 WSL IPv6 默认路由 via $VETH_LL dev eth0。"
    ROUTE_ADDED=1
fi
echo "WSL IPv6 addresses:"; ip -6 addr show dev eth0 | grep -E 'inet6'
echo "WSL IPv6 default route:"; ip -6 route show default

# tap0 (guest-facing segment)
echo
echo "=== [setup] tap0 IPv6 ($TAP_ULA/64, $TAP_LL/64) ==="
if ! ip link show tap0 >/dev/null 2>&1; then
    sudo -n ip tuntap add dev tap0 mode tap || fail "TAP_CREATE_FAILED" "无法创建 tap0。"
    TAP_CREATED=1
else
    echo "tap0 already exists; reusing it (will NOT be deleted at cleanup)"
fi
sudo -n ip addr add 10.0.2.2/24 dev tap0 2>/dev/null || true
sudo -n ip -6 addr add "$TAP_ULA/64" dev tap0 2>/dev/null || true
sudo -n ip -6 addr add "$TAP_LL/64" dev tap0 2>/dev/null || true
sudo -n sysctl -w net.ipv6.conf.tap0.accept_ra=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.autoconf=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.router_solicitations=0 >/dev/null 2>&1 || true
sudo -n sysctl -w net.ipv6.conf.tap0.dad_transmits=0 >/dev/null 2>&1 || true
sudo -n ip link set tap0 up || fail "TAP_UP_FAILED" "无法启用 tap0。"
sudo -n ip -6 route add "$ULA_PREFIX" dev tap0 2>/dev/null || true
echo "tap0 MAC=$(cat /sys/class/net/tap0/address 2>/dev/null)"
ip -br addr show tap0
ip -6 route show dev tap0

# nft NAT66: guest ULA -> WSL global address, so the whole chain can route
# back to WSL via the Windows /128 route installed above.
sudo -n nft delete table ip6 "$NFT_TABLE" 2>/dev/null || true
sudo -n nft -f - <<NFT || fail "NFT_NAT66_FAILED" "无法安装 WSL nft NAT66 规则。"
table ip6 $NFT_TABLE {
    chain post {
        type nat hook postrouting priority srcnat; policy accept;
        oifname "eth0" ip6 saddr $ULA_PREFIX snat to $WSL_V6_ADDR
    }
}
NFT
sudo -n nft list table ip6 "$NFT_TABLE"

# --- 3. WSL self egress test: proves the whole host forwarding chain -------
echo
echo "=== [preflight] WSL self ping6 $PUBLIC_V6 (host forwarding chain) ==="
{
    echo "SRC=$WSL_V6_ADDR DST=$PUBLIC_V6 VIA=$VETH_LL"
    ping6 -c 3 -W 3 "$PUBLIC_V6" 2>&1
} > "$WSELF" 2>&1
cat "$WSELF"
if ! grep -aqE '3 packets transmitted, 3 packets received' "$WSELF"; then
    fail "WSL_SELF_EGRESS_FAILED" \
        "WSL 自身无法 ping6 通公网 $PUBLIC_V6。宿主转发链未打通（常见原因：Windows 强主机模型/Hyper-V firewall 拦转发，或上游 NAT66 不翻译 WSL_V6_ADDR=$WSL_V6_ADDR）。可尝试把 WSL_V6_ADDR 改成宿主已验证可出机的源地址后重试。"
fi
echo "PASS: WSL self egress to $PUBLIC_V6 works (3/3)"

if [ "$PREFLIGHT_ONLY" = "1" ]; then
    echo
    echo "=== PREFLIGHT ONLY: host forwarding chain verified; no QEMU run ==="
    echo "FINAL VERDICT: 转发链已打通（WSL 层验证）；guest 出机需 team-lead 跑完整脚本"
    echo "ACCEPTANCE_RC=0"
    exit 0
fi

# --- 4. physical-side capture on WSL eth0 (the WSL<->Windows boundary) -----
echo
echo "=== [setup] WSL eth0 tcpdump: ip6 (WSL<->Windows boundary) ==="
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

# optional best-effort Windows WLAN capture (does not gate the verdict)
if [ "${ENABLE_HOST_PKTMON:-0}" = "1" ] && command -v pktmon.exe >/dev/null 2>&1; then
    echo "=== [setup] optional pktmon on Windows WLAN ==="
    pktmon.exe reset >/dev/null 2>&1 || true
    pktmon.exe filter add -ip6 >/dev/null 2>&1 || true
    pktmon.exe start --capture --pkt-size 0 -f "$PKTMON_ETL_WIN" >"$PKTMON_LOG" 2>&1 \
        && PKTMON_STARTED=1 \
        || { echo "WARN: pktmon start failed (non-fatal)"; cat "$PKTMON_LOG"; }
fi

# --- 5. guest command table (local heredoc; tools/lx/* untouched) ----------
# Static IPv6 (tap has no RA).  The guest must ping a PUBLIC address that is
# on no local segment; a 3/3 reply is therefore irrefutable egress proof.
cat > "$CMD" <<EOF
busybox sh /net.sh
busybox ip -6 addr add $GUEST_ULA/64 dev eth0
busybox ip -6 route add default via $TAP_ULA
busybox ping6 -c 3 -W 2 $PUBLIC_V6
poweroff
EOF
CBYTES=$(wc -c < "$CMD")
if [ "$CBYTES" -gt 504 ]; then echo "FATAL: guest command block $CBYTES > 504"; exit 2; fi
echo "guest command block: $CBYTES bytes"
cat "$CMD"

cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$CMD" || exit 1
rm -f "$SER" "$CON" "$QERR" "$PCAP" "$PCAP_DUMP"

# --- 6. launch QEMU: tap backend, NO SLIRP tftp/hostfwd, 0x5026 bridge -----
echo
echo "=== launching QEMU/KVM: NE2000 + TAP + 0x5026 bridge + filter-dump ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev tap,id=n0,ifname=tap0,script=no,downscript=no \
    -net nic,model=ne2k_isa,netdev=n0 \
    -object filter-dump,id=s20v6eg_pcap,netdev=n0,file="$PCAP" \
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
if [ "$PKTMON_STARTED" = "1" ]; then
    pktmon.exe stop >/dev/null 2>&1 || true
    pktmon.exe etl2pcap "$PKTMON_ETL_WIN" -o "$PKTMON_PCAP_WIN" >/dev/null 2>&1 || true
    cp -f /mnt/c/Users/Public/s20v6eg_wlan.pcap "$PKTMON_PCAP" 2>/dev/null || true
    stop_pktmon
fi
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
echo "=== VMM serial / bridge assertions ==="
ck "$SER" "[NET] NE2000 initialized, MAC=" "S1: L1 NE2000 initialized"
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: S2: bridge enabled exactly once (count=1)"
else
    echo "FAIL: S2: bridge enabled count=${enabled:-0} (expected exactly 1)"; rc=1
fi
ck_count "$SER" '\[BRIDGE\] tx=[0-9]+' "S3: guest frames reached the L1 NIC (tx > 0)"
ck_count "$SER" '\[BRIDGE\] rx=[0-9]+' "S4: tap frames were injected into the guest (rx > 0)"

echo
echo "=== guest console / IPv6 assertions ==="
ck "$CON" "[net] net ready" "G1: IPv4 bring-up via /net.sh completed"
ck "$CON" "ip -6 addr add $GUEST_ULA/64 dev eth0" "G2: guest executed static IPv6 configuration"
if grep -aqF "$GUEST_ULA > $TAP_ULA" "$PCAP_DUMP"; then
    echo "PASS: G3: guest sourced ICMPv6 from static $GUEST_ULA"
else
    echo "FAIL: G3: no ICMPv6 sourced from $GUEST_ULA in netdev pcap"; rc=1
fi
ck "$CON" "PING $PUBLIC_V6" "G4: guest actually ran ping6 $PUBLIC_V6"
g5=$(awk -v t="busybox ping6 -c 3 -W 2 $PUBLIC_V6" '
    index($0,t) { inblock=1; next }
    inblock && /^nxsh>/ { inblock=0 }
    inblock && /3 packets transmitted, 3 packets received/ { found=1 }
    END { print found+0 }
' "$CON" 2>/dev/null)
if [ "$g5" = "1" ]; then
    echo "PASS: G5 (STRICT): guest ping6 PUBLIC $PUBLIC_V6 reported 3/3 -- irrefutable egress proof"
    awk -v t="busybox ping6 -c 3 -W 2 $PUBLIC_V6" \
        'index($0,t){f=1} f{print} /3 packets transmitted, 3 packets received/ && f{exit}' \
        "$CON" | tail -8
else
    echo "FAIL: G5 (STRICT): guest ping6 PUBLIC $PUBLIC_V6 3/3 missing -- NOT EGRESS"; rc=1
fi

echo
echo "=== netdev pcap assertions (guest <-> tap0 boundary) ==="
ck_pair "$PCAP_DUMP" "ICMP6, echo request" "$GUEST_ULA > $PUBLIC_V6" \
        "P1: guest ICMPv6 echo request to PUBLIC $PUBLIC_V6 reached tap netdev"
ck_pair "$PCAP_DUMP" "ICMP6, echo reply" "$PUBLIC_V6 > $GUEST_ULA" \
        "P2: PUBLIC ICMPv6 echo reply reached guest"
if grep -aqF 'router advertisement' "$PCAP_DUMP"; then
    echo "FAIL: P3: SLIRP-style Router Advertisement present (wrong backend)"; rc=1
else
    echo "PASS: P3: no SLIRP Router Advertisement (tap backend confirmed)"
fi

echo
echo "=== WSL eth0 boundary capture assertions (WSL -> Windows -> physical) ==="
ETH_SIZE=$(stat -c %s "$ETH_PCAP" 2>/dev/null || echo 0)
if [ "${ETH_SIZE:-0}" -le 24 ]; then
    echo "FAIL: E1: eth0 pcap empty or header-only (size=${ETH_SIZE:-0})"
    echo "      tcpdump log: $(cat "$ETH_LOG" 2>/dev/null)"; rc=1
else
    echo "PASS: E1: eth0 boundary pcap has data (size=$ETH_SIZE)"
fi
if grep -aqF "$WSL_V6_ADDR > $PUBLIC_V6" "$ETH_DUMP"; then
    echo "PASS: E2 (STRICT): NAT66'd IPv6 to $PUBLIC_V6 left WSL eth0 (src=$WSL_V6_ADDR)"
    echo "      eth0: $(grep -aF "$WSL_V6_ADDR > $PUBLIC_V6" "$ETH_DUMP" | head -1)"
else
    echo "FAIL: E2 (STRICT): no NAT66'd IPv6 to $PUBLIC_V6 on WSL eth0 -- NOT EGRESS"; rc=1
fi
if grep -aqF "$PUBLIC_V6 > $WSL_V6_ADDR" "$ETH_DUMP"; then
    echo "PASS: E3: PUBLIC echo reply re-entered WSL eth0"
    echo "      eth0: $(grep -aF "$PUBLIC_V6 > $WSL_V6_ADDR" "$ETH_DUMP" | head -1)"
else
    echo "FAIL: E3: no PUBLIC echo reply on WSL eth0"; rc=1
fi
if [ -s "$PKTMON_PCAP" ]; then
    echo "INFO: optional Windows WLAN pktmon pcap saved: $PKTMON_PCAP ($(stat -c %s "$PKTMON_PCAP") bytes)"
fi
# Reverse guard: an on-segment-only success must never pass here.
if grep -aqF "PING $TAP_ULA" "$CON"; then
    echo "FAIL: E4: on-segment ping to $TAP_ULA detected (wrong target -- NOT EGRESS)"; rc=1
else
    echo "PASS: E4: no on-segment fallback target used"
fi

echo
echo "=== evidence excerpts ==="
echo "--- VMM serial ---"; grep -aE '\[NET\] NE2000|\[BRIDGE\]' "$SER" | head -25 || true
echo "--- guest console (IPv6 / ping6) ---"
tr -d '\r' < "$CON" | grep -aE '\[net\]|inet6|fd00:19:6|PING |packets transmitted|bytes from' | head -45 || true
echo "--- netdev pcap (ICMPv6) ---"; grep -aE 'ICMP6|IP6' "$PCAP_DUMP" | head -20 || true
echo "--- WSL eth0 pcap ---"; head -20 "$ETH_DUMP" 2>/dev/null || true
echo "--- qemu stderr ---"; tail -8 "$QERR" 2>/dev/null || true

echo
echo "=== resource cleanup ==="
cleanup
echo "tap0 removed (created=$TAP_CREATED); nft ip6 table $NFT_TABLE deleted"
echo "artifacts: $VMM $GDISK $SER $CON $QERR $PROBE $WSELF"
echo "pcaps: $PCAP / $PCAP_DUMP ; $ETH_PCAP / $ETH_DUMP"

echo
if [ $rc -eq 0 ]; then
    echo "=== FINAL VERDICT: 出物理网络（guest -> WSL NAT66 -> Windows 转发 -> WLAN -> 上游 -> $PUBLIC_V6） ==="
    echo "ACCEPTANCE_RC=0"
else
    echo "=== FINAL VERDICT: 未出物理网络（严格断言未全部满足） ==="
    echo "ACCEPTANCE_RC=1"
fi
exit $rc
