#!/bin/busybox sh
# Guest-side DHCP / DNS / UDP-echo evidence.
#
# The kernel has no built-in NIC driver: failover -> net_failover ->
# virtio_net, then eth0 up.  Deliberately NO static IPv4 address and NO
# default route here: 10.0.2.15/24, the 10.0.2.2 gateway and the 10.0.2.2
# DNS server must all arrive over DHCP from the VMM peer.
#
# Every external command is spelled "busybox <applet>": the initramfs has
# no /bin symlink farm.  No sleeps: a timer wakeup is expensive in this
# nested VMM.
M=/lib/modules/7.2.15+kali-amd64
say() { echo "[udp] $1"; }

say "loading failover stack"
busybox insmod $M/failover.ko     || say "failover: $?"
busybox insmod $M/net_failover.ko || say "net_failover: $?"
say "loading virtio_net"
busybox insmod $M/virtio_net.ko   || say "virtio_net: $?"

busybox ip link set eth0 up || say "ip link: $?"
say "eth0 up"

# --- real DHCP: Discover -> Offer -> Request -> Ack ---
# -n makes failure explicit, -q exits once the lease is bound.  The
# address/route/DNS are installed by /udhcpc.script, not below.
busybox udhcpc -i eth0 -n -q -s /udhcpc.script -t 5 -T 2
UDHCPC_RC=$?
say "udhcpc exit=$UDHCPC_RC"

say "ip addr show eth0"
busybox ip addr show eth0
say "ip route"
busybox ip route

ADDRS=$(busybox ip addr show eth0 2>/dev/null)
IP_OK=0
if busybox printf '%s\n' "$ADDRS" | busybox grep -q "10.0.2.15"; then
    IP_OK=1
else
    say "address 10.0.2.15 missing"
fi

# --- DNS over UDP to the VMM peer ---
say "nslookup nexos.test 10.0.2.2"
DNS_OUT=$(busybox nslookup nexos.test 10.0.2.2 2>&1)
busybox printf '%s\n' "$DNS_OUT"
DNS_OK=0
# The server banner is "Address:<TAB>10.0.2.2:53" while an A record is
# "Address: 10.0.2.2".  Require both the answer name and the exact answer
# line; a bare grep for 10.0.2.2 would go green on the banner alone.
if busybox printf '%s\n' "$DNS_OUT" | busybox grep -q "Name:" &&
   busybox printf '%s\n' "$DNS_OUT" | busybox grep -qF "Address: 10.0.2.2"; then
    DNS_OK=1
    say "dns answer ok"
else
    say "dns answer fail"
fi

# --- UDP echo to 10.0.2.2:7 from source port 45678 ---
# BusyBox nc in this image has no -u (verified with --help), so the static
# /udp_echo client built by build_initramfs.sh performs the datagram I/O:
# it reads the payload from stdin, sends one UDP datagram and writes the
# echoed bytes to stdout.
say "udp echo to 10.0.2.2:7"
RESULT=$(busybox printf 'NEXOS-UDP-OK\n' | /udp_echo 10.0.2.2 7 45678 2>/dev/null)
ECHO_RC=$?
say "echo rc=$ECHO_RC"
say "echo body=$RESULT"
ECHO_OK=0
if busybox printf '%s\n' "$RESULT" | busybox grep -q "NEXOS-UDP-OK"; then
    ECHO_OK=1
    say "echo ok"
else
    say "echo fail"
fi

# Announce readiness before the verdict so a crash after this line can be
# told apart from a script that never got here.
say "ready"
if [ "$IP_OK" -eq 1 ] && [ "$DNS_OK" -eq 1 ] && [ "$ECHO_OK" -eq 1 ]; then
    say "MATCH"
    exit 0
else
    say "MISMATCH"
    exit 1
fi
